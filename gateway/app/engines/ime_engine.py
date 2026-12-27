"""云输入法：纯 Python 的整句拼音引擎（词典 + 词频 + DP 组句 + 简拼 + 上下文加分）。

路线选择与边界（详见 gateway/README.md 第三方/已知限制小节）：
- 不依赖 librime：目标机无 docker、内存小，librime 的 Python 绑定在 PyPI 无成熟
  维护版本，Ubuntu 包名也有 librime1 / librime1t64 差异，还要在目标机编译/部署；
  纯 Python 只依赖标准库，运行时零外部依赖、无需外网；
- 词典词频在构建期由 scripts/build_ime_lexicon.py 从 rime-essay + jieba 词表生成，
  运行时只加载一个压缩二进制（data/ime_lexicon.bin）；
- 整句候选来自词图的 DP（k-best），简拼来自首字母索引，上下文 ctx 用“与上一词
  能组成词典里的词”做轻量重排（没有完整二元语言模型，见 README 已知限制）。

候选输出约束：每个候选不含空白、≤20 个 UTF-8 字节（60B，设备侧每候选 64 字节
缓冲，留给结尾 NUL 1 字节）；超长候选按完整字符截断，不会切出半截多字节字符。
"""
from __future__ import annotations

import array
import logging
import math
import os
import struct
import sys
import zlib
from dataclasses import dataclass
from typing import Optional

from ..config import Settings
from ..errors import CAP_NOT_READY, IME_BAD_PY, IME_INTERNAL, IME_PY_TOO_LONG, GwError, err

logger = logging.getLogger("t5gw.ime")

MAGIC = b"T5IMELX3\n"
MAX_CAND_BYTES = 60  # 设备 GW_IME_WORD_MAX=64（含 NUL），20 个汉字全句上屏
MAX_PY_LEN = 40
ENTRY_TAKE = 6  # 每个拼音键参与组句的候选词条数（按词频取前 N）
DP_K = 12  # 每个拼音位置的 k-best 路径数
PREFIX_TAKE = 12  # 不完整输入时，前缀/补全候选数量

# 用于 partial 提示的合法音节表（与构建期 pypinyin 输出一致，仅小写 a-z）
_PYLLABLES_RAW = (
    "a ai an ang ao ba bai ban bang bao bei ben beng bi bian biao bie bin bing bo bu "
    "ca cai can cang cao ce ceng cha chai chan chang chao che chen cheng chi chong chou chu "
    "chuai chuan chuang chui chun chuo ci cong cou cu cuan cui cun cuo da dai dan dang dao de "
    "deng di dia dian diao die ding diu dong dou du duan dui dun duo e en er fa fan fang fei fen "
    "feng fo fou fu ga gai gan gang gao ge gei gen geng gong gou gu gua guai guan guang gui gun "
    "guo ha hai han hang hao he hei hen heng hong hou hu hua huai huan huang hui hun huo ji jia "
    "jian jiang jiao jie jin jing jiong jiu ju juan jue jun ka kai kan kang kao ke kei ken keng "
    "kong kou ku kua kuai kuan kuang kui kun kuo la lai lan lang lao le lei leng li lia lian liang "
    "liao lie lin ling liu long lou lu lv luan lue lun luo ma mai man mang mao me mei men meng mi "
    "mian miao mie min ming miu mo mou mu na nai nan nang nao ne nei nen neng ni nian niang niao "
    "nie nin ning niu nong nu nv nuan nue nuo o ou pa pai pan pang pao pei pen peng pi pian piao "
    "pie pin ping po pou pu qi qia qian qiang qiao qie qin qing qiong qiu qu quan que qun ran rang "
    "rao re ren reng rong rou ru ruan rui run ruo sa sai san sang sao se sen seng sha shai shan "
    "shang shao she shen sheng shi shou shu shua shuai shuan shuang shui shun shuo si song sou su "
    "suan sui sun suo ta tai tan tang tao te teng ti tian tiao tie ting tong tou tu tuan tui tun "
    "tuo wa wai wan wang wei wen weng wo wu xi xia xian xiang xiao xie xin xing xiong xiu xu xuan "
    "xue xun ya yan yang yao ye yi yin ying yo yong you yu yuan yue yun za zai zan zang zao ze zei "
    "zen zeng zha zhai zhan zhang zhao zhe zhen zheng zhi zhong zhou zhu zhua zhuai zhuan zhuang "
    "zhui zhun zhuo zi zong zou zu zuan zui zun zuo"
).split()
VALID_SYLLABLES = set(_PYLLABLES_RAW)


def sanitize_candidate(text: str) -> Optional[str]:
    """候选清洗：去空白/控制字符，按 UTF-8 字节上限在完整字符边界截断。

    返回 None 表示该候选不可展示。截断后仍是合法 UTF-8 文本。
    """
    if not isinstance(text, str):
        return None
    text = text.strip()
    if not text:
        return None
    # 候选必须是纯文本，不能含空白/控制字符
    for ch in text:
        if ch.isspace() or ord(ch) < 0x20 or ord(ch) == 0x7F:
            return None
    out: list[str] = []
    used = 0
    for ch in text:
        n = len(ch.encode("utf-8"))
        if used + n > MAX_CAND_BYTES:
            break
        out.append(ch)
        used += n
    if not out:
        return None
    return "".join(out)


class KeyIndex:
    """按 key(UTF-8 字节序) 排序的紧凑索引：key -> [(word_id, weight), ...]。

    用 bytes blob + 偏移数组而不是 dict[str, list]，节省约一半常驻内存；
    单个 key 内的词条已按 weight 降序，分页/DP 直接读区间即可。
    """

    __slots__ = ("blob", "key_off", "entry_off", "ids", "weights", "n_keys")

    def __init__(self, blob: bytes, key_off: array.array, entry_off: array.array,
                 ids: array.array, weights: array.array) -> None:
        self.blob = blob
        self.key_off = key_off
        self.entry_off = entry_off
        self.ids = ids
        self.weights = weights
        self.n_keys = max(0, len(key_off) - 1)

    def _key_at(self, idx: int) -> bytes:
        return self.blob[self.key_off[idx]:self.key_off[idx + 1]]

    def find(self, key: bytes) -> int:
        """二分查找 key，返回 key 下标；没有返回 -1。"""
        lo, hi = 0, self.n_keys - 1
        blob = self.blob
        off = self.key_off
        while lo <= hi:
            mid = (lo + hi) // 2
            k = blob[off[mid]:off[mid + 1]]
            if k < key:
                lo = mid + 1
            elif k > key:
                hi = mid - 1
            else:
                return mid
        return -1

    def range_of(self, key_idx: int) -> tuple[int, int]:
        return self.entry_off[key_idx], self.entry_off[key_idx + 1]

    def prefix_ids(self, prefix: bytes, limit: int = PREFIX_TAKE,
                   max_scan_keys: int = 4000) -> list[tuple[int, int]]:
        """返回所有以 prefix 开头的 key 下权重最高的若干 (word_id, weight)。"""
        lo, hi = 0, self.n_keys
        blob = self.blob
        off = self.key_off
        # lower_bound(prefix)
        while lo < hi:
            mid = (lo + hi) // 2
            if blob[off[mid]:off[mid + 1]] < prefix:
                lo = mid + 1
            else:
                hi = mid
        collected: list[tuple[int, int]] = []
        scanned = 0
        idx = lo
        while idx < self.n_keys and scanned < max_scan_keys:
            k = blob[off[idx]:off[idx + 1]]
            if not k.startswith(prefix):
                break
            start, end = self.entry_off[idx], self.entry_off[idx + 1]
            # 每个 key 只取权重最高的几条，避免短前缀扫描爆炸
            take = min(end - start, 3)
            for p in range(start, start + take):
                collected.append((self.ids[p], self.weights[p]))
            idx += 1
            scanned += 1
        collected.sort(key=lambda x: -x[1])
        return collected[:limit]


@dataclass
class _Lexicon:
    word_blob: bytes
    word_off: array.array
    word_freq: array.array
    py_index: KeyIndex
    char_index: KeyIndex
    jp_index: KeyIndex
    penalty: float
    max_key_len: int

    def word_at(self, wid: int) -> str:
        return self.word_blob[self.word_off[wid]:self.word_off[wid + 1]].decode("utf-8")

    def word_id_of(self, word: str) -> int:
        """按词文本二分查找词 id（ctx 加分用；词表按 UTF-8 字节序存）。"""
        key = word.encode("utf-8")
        lo, hi = 0, len(self.word_off) - 2
        blob = self.word_blob
        off = self.word_off
        while lo <= hi:
            mid = (lo + hi) // 2
            w = blob[off[mid]:off[mid + 1]]
            if w < key:
                lo = mid + 1
            elif w > key:
                hi = mid - 1
            else:
                return mid
        return -1


class ImeEngine:
    """输入法引擎：load() 一次，query() 无锁（只读结构，多线程安全）。"""

    def __init__(self, settings: Settings) -> None:
        self.settings = settings
        self.loaded = False
        self._lex: Optional[_Lexicon] = None

    # ---------- 加载 ----------
    def load(self) -> None:
        path = self.settings.ime_lexicon_path
        if not os.path.isfile(path):
            logger.warning("IME 词典缺失: %s（ime 能力将不可用）", path)
            self.loaded = False
            return
        try:
            with open(path, "rb") as f:
                magic = f.read(len(MAGIC))
                if magic != MAGIC:
                    raise ValueError("词典文件版本不匹配")
                (plen,) = struct.unpack("<I", f.read(4))
                payload = zlib.decompress(f.read(plen))
            self._lex = _parse_lexicon(payload)
            self.loaded = True
            logger.info("IME 词典已就绪: %s（词 %d）", path, len(self._lex.word_freq))
        except Exception as e:  # noqa: BLE001
            logger.error("IME 词典加载失败: %s", e)
            self._lex = None
            self.loaded = False

    # ---------- 查询 ----------
    def suggest(self, py: str, ctx: list[str] | None, max_cands: int,
                page: int = 0) -> tuple[list[str], list[str], bool]:
        """返回 (cands, partial, more)。py 已由 ImeService 校验。"""
        if not self.loaded or self._lex is None:
            raise err(CAP_NOT_READY, "输入法暂不可用")
        if not py:
            return [], [], False
        page_size = max(1, min(int(max_cands or 9), 9))
        page = max(0, int(page or 0))
        pool_limit = min(2000, (page + 1) * page_size + 8)
        lex = self._lex

        cands_scored: list[tuple[float, int, str]] = []
        seq = 0

        def add(score: float, text: str) -> None:
            nonlocal seq
            cands_scored.append((score, seq, text))
            seq += 1

        # 1) 整串精确匹配（整词/单字），按词频降序
        py_b = py.encode("utf-8")
        full_idx = lex.py_index.find(py_b)
        exact_total = 0
        if full_idx >= 0:
            start, end = lex.py_index.range_of(full_idx)
            exact_total = end - start
            take_end = min(end, start + pool_limit)
            for p in range(start, take_end):
                wid = lex.py_index.ids[p]
                weight = lex.py_index.weights[p]
                add(math.log(weight + 1) - lex.penalty, lex.word_at(wid))

        # 2) DP 组句（覆盖整串的 k-best 路径）
        best = self._dp(lex, py_b, lex.py_index, min_len=1, max_len=lex.max_key_len)
        full_paths = best[len(py)]
        if full_paths:
            for score, text in full_paths[:DP_K]:
                add(score, text)

        # 2b) 单字母输入（如 "n"）虽然能命中 嗯/唔 这类读音，但仍补上单字前缀候选
        if len(py) == 1:
            for wid, w in lex.char_index.prefix_ids(py_b, limit=PREFIX_TAKE):
                add(math.log(w + 1) - lex.penalty, lex.word_at(wid))

        # 2c) 已打完的音节串后可能还有更长词（如 "niha" -> 你好），
        #     即使整串本身也合法（你能打出“你哈”）也把更长词列出来
        if len(py) >= 3:
            for wid, w in lex.py_index.prefix_ids(py_b, limit=PREFIX_TAKE):
                add(math.log(w + 1) - lex.penalty - 4.0, lex.word_at(wid))

        # 3) 整串无法完全匹配（不完整拼音 / 简拼）时的兜底
        if not full_paths:
            self._add_partial(lex, py, py_b, best, add)
            jp_idx = lex.jp_index.find(py_b)
            if jp_idx >= 0:
                s, e = lex.jp_index.range_of(jp_idx)
                for p in range(s, min(e, s + pool_limit)):
                    wid = lex.jp_index.ids[p]
                    w = lex.jp_index.weights[p]
                    add(math.log(w + 1) - lex.penalty - 1.5, lex.word_at(wid))
            # 多词简拼（如 "jttq" -> 今天天气）：用简拼索引做一次 DP
            jp_best = self._dp(lex, py_b, lex.jp_index, min_len=2, max_len=4, max_take=4)
            for score, text in jp_best[len(py)][:DP_K]:
                add(score - 1.5, text)

        # 4) 上下文轻量重排（ctx 已上屏文本与候选能组成词典词时加分）
        if ctx:
            self._apply_ctx(lex, ctx, cands_scored)

        # 5) 排序 -> 清洗（去重/去空白/截断字节）-> 分页
        cands_scored.sort(key=lambda x: (-x[0], x[1]))
        seen: set[str] = set()
        clean: list[str] = []
        for _, _, text in cands_scored:
            c = sanitize_candidate(text)
            if c is None or c in seen:
                continue
            seen.add(c)
            clean.append(c)

        pos = page * page_size
        end_pos = pos + page_size
        page_cands = clean[pos:end_pos]
        more = len(clean) > end_pos
        # 精确匹配被 pool 截断但实际仍有后续页时，也要标记 more
        if not more and exact_total > end_pos and len(clean) >= end_pos:
            more = True
        return page_cands, self._partials(py), more

    # ---------- DP ----------
    def _dp(self, lex: _Lexicon, py_b: bytes, index, min_len: int = 1,
            max_len: int = 0, max_take: int = ENTRY_TAKE) -> list[list[tuple[float, str]]]:
        """按拼音位置做 k-best DP，返回每个位置的最优若干 (score, text)。

        index 可以是整拼索引或简拼索引；max_len=0 表示用整拼最大 key 长度。
        """
        n = len(py_b)
        max_len = max_len or lex.max_key_len
        best: list[list[tuple[float, str]]] = [[] for _ in range(n + 1)]
        best[0] = [(0.0, "")]
        cache: dict[int, str] = {}

        def word_text(wid: int) -> str:
            t = cache.get(wid)
            if t is None:
                t = lex.word_at(wid)
                cache[wid] = t
            return t

        for i in range(n):
            cur = best[i]
            if not cur:
                continue
            cur.sort(key=lambda x: -x[0])
            if len(cur) > DP_K:
                cur = cur[:DP_K]
                best[i] = cur
            max_j = min(n, i + max_len)
            for j in range(i + min_len, max_j + 1):
                key = py_b[i:j]
                idx = index.find(key)
                if idx < 0:
                    continue
                s, e = index.range_of(idx)
                take = min(e - s, max_take)
                if take <= 0:
                    continue
                bucket = best[j]
                for p in range(s, s + take):
                    wid = index.ids[p]
                    weight = index.weights[p]
                    sc = math.log(weight + 1) - lex.penalty
                    wt = word_text(wid)
                    for base_score, base_text in cur:
                        bucket.append((base_score + sc, base_text + wt))
                if len(bucket) > DP_K * 3:
                    bucket.sort(key=lambda x: -x[0])
                    del bucket[DP_K:]
        if n > 0 and best[n]:
            best[n].sort(key=lambda x: -x[0])
            dedup: list[tuple[float, str]] = []
            seen: set[str] = set()
            for sc, txt in best[n]:
                if txt not in seen:
                    seen.add(txt)
                    dedup.append((sc, txt))
                if len(dedup) >= DP_K:
                    break
            best[n] = dedup
        return best

    def _add_partial(self, lex: _Lexicon, py: str, py_b: bytes,
                     best: list[list[tuple[float, str]]], add) -> None:
        """输入不完整（最后一个音节只打了一半）时的候选补全。"""
        n = len(py)

        # a) 整串作为某个更长词拼音的前缀：如 "nih" -> 你好
        if len(py) >= 2:
            for wid, w in lex.py_index.prefix_ids(py_b, limit=PREFIX_TAKE):
                add(math.log(w + 1) - lex.penalty, lex.word_at(wid))

        # b) 找到已经能完全匹配的最长前缀位置
        reach_i = 0
        # 至少消费 2 个字母才算“前缀”，避免 "nh" 被单字母读音 "n"(嗯) 抢走简拼
        for i in range(n - 1, 1, -1):
            if best[i]:
                reach_i = i
                break
        if reach_i > 0:
            best[reach_i].sort(key=lambda x: -x[0])
            for base_score, base_text in best[reach_i][:DP_K]:
                # 已消费前缀本身也给出候选（如 "woyaoch" -> 我要吃），
                # 略低于完整词前缀补全，避免 "nih" 里裸“你”压过“你好”
                add(base_score - 4.0, base_text)
            rem_b = py_b[reach_i:]
            # 最后一个音节只打了一半：只用单字补全（避免“你+好的”“我要产品”这种怪组合）
            for wid, w in lex.char_index.prefix_ids(rem_b, limit=PREFIX_TAKE):
                sc = math.log(w + 1) - lex.penalty - 1.0
                for base_score, base_text in best[reach_i][:3]:
                    add(base_score + sc, base_text + lex.word_at(wid))
        else:
            # 从第 0 个字母起就还只是半个音节，如 "n" / "zh"
            for wid, w in lex.char_index.prefix_ids(py_b, limit=PREFIX_TAKE):
                add(math.log(w + 1) - lex.penalty - 1.0, lex.word_at(wid))
            if len(py) >= 2:
                for wid, w in lex.py_index.prefix_ids(py_b, limit=PREFIX_TAKE):
                    add(math.log(w + 1) - lex.penalty - 1.0, lex.word_at(wid))

    def _apply_ctx(self, lex: _Lexicon, ctx: list[str],
                   cands_scored: list[tuple[float, int, str]]) -> None:
        """ctx 轻量重排：优先候选与已上屏的上一词存在词典搭配。

        没有完整二元语言模型，这里只做“词表里能否组成词”的启发式；有上下文
        数据时能纠正同音单字（如 ctx=["吃"] + "fan" -> 饭），没有时不影响排序。
        """
        last = ""
        for item in reversed(ctx):
            if isinstance(item, str) and item.strip():
                last = item.strip()
                break
        if not last:
            return
        last = last[-4:]  # 只关心末尾几个字
        for k in range(len(cands_scored)):
            score, seq, text = cands_scored[k]
            boost = 0.0
            # 整候选/候选前两字与上一词末字组成词
            for frag in (text[:2], text[:1]):
                if frag:
                    fid = lex.word_id_of(last + frag)
                    if fid >= 0:
                        boost = max(boost, 0.55 * math.log(lex.word_freq[fid] + 1))
            fid = lex.word_id_of(last[-1] + text[:1])
            if fid >= 0:
                boost = max(boost, 0.30 * math.log(lex.word_freq[fid] + 1))
            if boost:
                cands_scored[k] = (score + boost, seq, text)

    # ---------- partial 提示 ----------
    @staticmethod
    def _partials(py: str) -> list[str]:
        """返回按合法音节切分出的前缀拼音串（不含整串），供板子提示。"""
        out: list[str] = []
        i = 0
        n = len(py)
        acc = ""
        while i < n:
            matched = ""
            for j in range(min(n, i + 6), i, -1):
                if py[i:j] in VALID_SYLLABLES:
                    matched = py[i:j]
                    break
            if not matched:
                # 无法继续切分（例如简拼/未打完），保留已有前缀后停止
                break
            acc += matched
            i += len(matched)
            if i < n:
                out.append(acc)
        return out


def _u32_arr(b: bytes) -> array.array:
    a = array.array("I")
    a.frombytes(b)
    if sys.byteorder != "little":
        a.byteswap()
    return a


def _parse_lexicon(payload: bytes) -> _Lexicon:
    pos = 0

    def take(n: int) -> bytes:
        nonlocal pos
        if pos + n > len(payload):
            raise ValueError("词典数据截断")
        b = payload[pos:pos + n]
        pos += n
        return b

    def u32() -> int:
        return struct.unpack("<I", take(4))[0]

    penalty, _nwords, wblob_len, woff_len, wfreq_len = struct.unpack("<dIIII", take(24))
    wblob = take(wblob_len)
    woff = _u32_arr(take(woff_len))
    wfreq = _u32_arr(take(wfreq_len))

    def read_index() -> KeyIndex:
        blob_len = u32()
        blob = take(blob_len)
        ko = _u32_arr(take(u32() * 4))
        eo = _u32_arr(take(u32() * 4))
        ids = _u32_arr(take(u32() * 4))
        weights = _u32_arr(take(u32() * 4))
        return KeyIndex(blob, ko, eo, ids, weights)

    py_index = read_index()
    char_index = read_index()
    jp_index = read_index()

    max_len = 1
    for idx in range(py_index.n_keys):
        ln = py_index.key_off[idx + 1] - py_index.key_off[idx]
        if ln > max_len:
            max_len = ln
    return _Lexicon(
        word_blob=wblob, word_off=woff, word_freq=wfreq,
        py_index=py_index, char_index=char_index, jp_index=jp_index,
        penalty=penalty, max_key_len=max_len,
    )


class ImeService:
    def __init__(self, engine: ImeEngine, settings: Settings) -> None:
        self.engine = engine
        self.settings = settings

    @property
    def ready(self) -> bool:
        return self.engine.loaded

    def suggest(self, py: str, ctx: list[str] | None, max_cands: int | None = None,
                page: int = 0):
        py = (py or "").strip().lower()
        if len(py) > MAX_PY_LEN:
            raise err(IME_PY_TOO_LONG, "拼音串过长（不超过 40 字符）")
        if py and (not py.isascii() or not py.isalpha()):
            raise err(IME_BAD_PY, "拼音仅支持小写字母 a-z")
        max_c = max_cands if max_cands is not None else self.settings.ime_max_cands
        try:
            max_c = int(max_c)
        except (TypeError, ValueError):
            max_c = self.settings.ime_max_cands
        max_c = min(max(1, max_c), self.settings.ime_max_cands)
        try:
            page_i = int(page)
        except (TypeError, ValueError):
            page_i = 0
        if page_i < 0:
            page_i = 0
        if not py:
            return [], [], False
        try:
            cands, partials, more = self.engine.suggest(py, ctx or [], max_c, page_i)
        except GwError:
            raise
        except Exception:  # noqa: BLE001
            logger.exception("IME 查询异常")
            raise err(IME_INTERNAL, "输入法查询失败")
        return cands, partials, more
