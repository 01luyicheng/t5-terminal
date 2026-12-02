"""云输入法：自建 Trie + 词频 + 拼音音节切分。设计文档 §4.1 G3。

- 词库 JSON 常驻内存：{"元音": [{"w":"你好","f":10000}, ...], ...}
- 音节切分：把拼音串切成一串合法音节（如 "nihao" -> "ni"+"hao"）。
- 候选：按词频排序，最多 9 个；partial 返回剩余拼音串供提示。
- 无第三方依赖，纯 Python，9 候选 <50ms。
"""
from __future__ import annotations

import json
import os
import re
from dataclasses import dataclass, field

from ..config import Settings
from ..errors import IME_INTERNAL, IME_PY_TOO_LONG, err

# 合法拼音音节表（含整体认读），用于切分校验
VALID_SYLLABLES = {
    "a", "ai", "an", "ang", "ao", "ba", "bai", "ban", "bang", "bao", "bei",
    "ben", "beng", "bi", "bian", "biao", "bie", "bin", "bing", "bo", "bu", "ca",
    "cai", "can", "cang", "cao", "ce", "ceng", "cha", "chai", "chan", "chang",
    "chao", "che", "chen", "cheng", "chi", "chong", "chou", "chu", "chuai",
    "chuan", "chuang", "chui", "chun", "chuo", "ci", "cong", "cou", "cu", "cuan",
    "cui", "cun", "cuo", "da", "dai", "dan", "dang", "dao", "de", "deng", "di",
    "dia", "dian", "diao", "die", "ding", "diu", "dong", "dou", "du", "duan",
    "dui", "dun", "duo", "e", "en", "er", "fa", "fan", "fang", "fei", "fen",
    "feng", "fo", "fou", "fu", "ga", "gai", "gan", "gang", "gao", "ge", "gei",
    "gen", "geng", "gong", "gou", "gu", "gua", "guai", "guan", "guang", "gui",
    "gun", "guo", "ha", "hai", "han", "hang", "hao", "he", "hei", "hen", "heng",
    "hong", "hou", "hu", "hua", "huai", "huan", "huang", "hui", "hun", "huo",
    "ji", "jia", "jian", "jiang", "jiao", "jie", "jin", "jing", "jiong", "jiu",
    "ju", "juan", "jue", "jun", "ka", "kai", "kan", "kang", "kao", "ke", "kei",
    "ken", "keng", "kong", "kou", "ku", "kua", "kuai", "kuan", "kuang", "kui",
    "kun", "kuo", "la", "lai", "lan", "lang", "lao", "le", "lei", "leng", "li",
    "lia", "lian", "liang", "liao", "lie", "lin", "ling", "liu", "long", "lou",
    "lu", "lv", "luan", "lue", "lun", "luo", "ma", "mai", "man", "mang", "mao",
    "me", "mei", "men", "meng", "mi", "mian", "miao", "mie", "min", "ming", "miu",
    "mo", "mou", "mu", "na", "nai", "nan", "nang", "nao", "ne", "nei", "nen",
    "neng", "ni", "nian", "niang", "niao", "nie", "nin", "ning", "niu", "nong",
    "nu", "nv", "nuan", "nue", "nuo", "o", "ou", "pa", "pai", "pan", "pang",
    "pao", "pei", "pen", "peng", "pi", "pian", "piao", "pie", "pin", "ping", "po",
    "pou", "pu", "qi", "qia", "qian", "qiang", "qiao", "qie", "qin", "qing", "qiong",
    "qiu", "qu", "quan", "que", "qun", "ran", "rang", "rao", "re", "ren", "reng",
    "rong", "rou", "ru", "ruan", "rui", "run", "ruo", "sa", "sai", "san", "sang",
    "sao", "se", "sen", "seng", "sha", "shai", "shan", "shang", "shao", "she",
    "shen", "sheng", "shi", "shou", "shu", "shua", "shuai", "shuan", "shuang",
    "shui", "shun", "shuo", "si", "song", "sou", "su", "suan", "sui", "sun", "suo",
    "ta", "tai", "tan", "tang", "tao", "te", "teng", "ti", "tian", "tiao", "tie",
    "ting", "tong", "tou", "tu", "tuan", "tui", "tun", "tuo", "wa", "wai", "wan",
    "wang", "wei", "wen", "weng", "wo", "wu", "xi", "xia", "xian", "xiang", "xiao",
    "xie", "xin", "xing", "xiong", "xiu", "xu", "xuan", "xue", "xun", "ya", "yan",
    "yang", "yao", "ye", "yi", "yin", "ying", "yo", "yong", "you", "yu", "yuan",
    "yue", "yun", "za", "zai", "zan", "zang", "zao", "ze", "zei", "zen", "zeng",
    "zha", "zhai", "zhan", "zhang", "zhao", "zhe", "zhen", "zheng", "zhi", "zhong",
    "zhou", "zhu", "zhua", "zhuai", "zhuan", "zhuang", "zhui", "zhun", "zhuo", "zi",
    "zong", "zou", "zu", "zuan", "zui", "zun", "zuO",
}

_PY_RE = re.compile(r"^[a-z]+$")


@dataclass
class DictEntry:
    word: str
    freq: int


@dataclass
class ImeEngine:
    settings: Settings
    entries: dict[str, list[dict]] = field(default_factory=dict)  # 音节 -> [{"w","f"}]
    loaded: bool = False

    # ---------- 加载 ----------
    def load(self) -> None:
        path = self.settings.ime_dict_path
        if not os.path.isfile(path):
            # 空词库也允许（返回空候选）
            self.entries = {}
            self.loaded = True
            return
        with open(path, "r", encoding="utf-8") as f:
            data = json.load(f)
        # 期望 {"ni":[{"w":"你","f":..},{"w":"拟","f":..}], ...}
        self.entries = {k: v for k, v in data.items() if isinstance(v, list)}
        self.loaded = True

    # ---------- 音节切分 ----------
    def segment(self, py: str) -> list[str] | None:
        """把拼音串切成一串合法音节；失败返回 None。"""
        py = py.strip()
        n = len(py)
        # 动态规划/记忆化搜索，找一条覆盖全串的合法切分
        from functools import lru_cache

        @lru_cache(maxsize=None)
        def dfs(i: int):
            if i == n:
                return []
            for j in range(n, i, -1):  # 优先长的音节
                cand = py[i:j]
                if cand in VALID_SYLLABLES:
                    rest = dfs(j)
                    if rest is not None:
                        return [cand] + rest
            return None

        return dfs(0)

    # ---------- 查询 ----------
    def query(self, py: str, max_cands: int = 9) -> tuple[list[str], list[str]]:
        """返回 (cands, partials)。py 已校验。"""
        seg = self.segment(py)
        if not seg:
            return [], []
        # 整串精确匹配（整词）
        exact = self.entries.get(py, [])
        cands: list[tuple[int, str]] = []
        seen: set[str] = set()
        for item in sorted(exact, key=lambda x: x.get("f", 0), reverse=True):
            w = item.get("w", "")
            if w and w not in seen:
                cands.append((item.get("f", 0), w))
                seen.add(w)

        # 逐音节单字候选补充（前缀提示）
        if len(cands) < max_cands:
            for syl in seg:
                for item in sorted(self.entries.get(syl, []),
                                   key=lambda x: x.get("f", 0), reverse=True):
                    w = item.get("w", "")
                    if w and w not in seen:
                        cands.append((item.get("f", 0), w))
                        seen.add(w)
                    if len(cands) >= max_cands * 3:
                        break

        # 按词频排序，取前 max_cands
        cands.sort(key=lambda x: x[0], reverse=True)
        final = [w for _, w in cands[:max_cands]]

        # partial：返回前缀拼音串供候选栏提示（剩余未消费音节）
        partials = self._partials(py, seg)
        return final, partials

    def _partials(self, py: str, seg: list[str]) -> list[str]:
        """partial：返回 py 的所有合法前缀拼音串（用于候选栏滚动提示）。"""
        out: list[str] = []
        acc = ""
        for s in seg:
            acc += s
            if acc != py:
                out.append(acc)
        return out


class ImeService:
    def __init__(self, engine: ImeEngine, settings: Settings) -> None:
        self.engine = engine
        self.settings = settings

    @property
    def ready(self) -> bool:
        return self.engine.loaded

    def suggest(self, py: str, ctx: list[str] | None, max_cands: int | None):
        py = (py or "").strip().lower()
        if len(py) > 40:
            raise err(IME_PY_TOO_LONG, "拼音串过长（不超过 40 字符）")
        if py and not _PY_RE.match(py):
            raise err(IME_PY_TOO_LONG, "拼音仅支持小写字母 a-z")
        max_c = max_cands or self.settings.ime_max_cands
        max_c = min(max(1, max_c), self.settings.ime_max_cands)
        # 空虚 py 返回空候选
        if not py:
            return [], [], (ctx or [])
        try:
            cands, partials = self.engine.query(py, max_c)
        except Exception:  # noqa: BLE001
            raise err(IME_INTERNAL, "输入法查询失败")
        return cands, partials, (ctx or [])
