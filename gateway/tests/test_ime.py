"""B 项：真实 IME 引擎测试（不 mock）。"""
from __future__ import annotations

import time

import pytest

from app.config import load_settings
from app.engines.ime_engine import (
    MAX_CAND_BYTES,
    ImeEngine,
    ImeService,
    sanitize_candidate,
)


@pytest.fixture(scope="module")
def ime():
    s = load_settings()
    eng = ImeEngine(s)
    eng.load()
    assert eng.loaded, "真实词库加载失败（data/ime_lexicon.bin）"
    return ImeService(eng, s)


# ---------- 首选断言：整句 / 词组 / 单字 / 简拼 ----------
SENTENCE_CASES = [
    ("woyaochifan", "我要吃饭"),
    ("nihao", "你好"),
    ("jintian", "今天"),
    ("tianqi", "天气"),
    ("womenshi", "我们是"),
    ("zhongguo", "中国"),
    ("xuexi", "学习"),
    ("woaini", "我爱你"),
    ("zaijian", "再见"),
    ("quchifan", "去吃饭"),
    ("dajiahao", "大家好"),
    ("xiexie", "谢谢"),
    ("qingwen", "请问"),
    ("shenme", "什么"),
    ("zenmeyang", "怎么样"),
    ("mingtianhui", "明天会"),
    ("duibuqi", "对不起"),
    ("meiguanxi", "没关系"),
    ("meiwenti", "没问题"),
    ("bukeyi", "不可以"),
    ("haode", "好的"),
    ("zaoshanghao", "早上好"),
    ("wanshanghao", "晚上好"),
    ("woyaohuijia", "我要回家"),
    ("woxihuanni", "我喜欢你"),
    ("jintianhenkaixin", "今天很开心"),
    ("zheshi", "这是"),
    ("zhongguorenmin", "中国人民"),
    ("duoshaoqian", "多少钱"),
    ("wobuqingchu", "我不清楚"),
]


@pytest.mark.parametrize("py,expected", SENTENCE_CASES)
def test_sentence_first_choice(ime, py, expected):
    cands, partial, more = ime.suggest(py, [], 9, 0)
    assert cands, f"{py} 无候选"
    assert cands[0] == expected
    assert len(cands) <= 9
    assert isinstance(more, bool)
    assert isinstance(partial, list)


@pytest.mark.parametrize("py,expected", [
    ("ni", "你"), ("hao", "好"), ("shi", "是"), ("wo", "我"),
    ("tian", "天"), ("qu", "去"), ("ren", "人"), ("zhong", "中"),
])
def test_single_char_first_choice(ime, py, expected):
    cands, _, _ = ime.suggest(py, [], 9, 0)
    assert cands[0] == expected


@pytest.mark.parametrize("py,expected_in", [
    ("nh", "你好"),
    ("zg", "中国"),
    ("sj", "时间"),
])
def test_jianpin_has_candidates(ime, py, expected_in):
    cands, _, _ = ime.suggest(py, [], 9, 0)
    assert cands, f"简拼 {py} 无候选"
    assert expected_in in cands


def test_jianpin_multi_word_phrase(ime):
    cands, _, _ = ime.suggest("jttq", [], 9, 0)
    assert "今天天气" in cands


def test_six_char_sentence_full_within_60_bytes(ime):
    """设备每候选 64 字节缓冲：6 个汉字 18B 在 60B 上限内，整句首选完整上屏。

    设备侧已把 GW_IME_WORD_MAX 从 16B 放宽到 64B（服务端 MAX_CAND_BYTES 同步
    60B），任务书里 “jintiantianqibucuo -> 今天天气不错” 的整句首选可直接上屏。
    """
    cands, _, _ = ime.suggest("jintiantianqibucuo", [], 9, 0)
    assert cands[0] == "今天天气不错"
    assert cands[0].startswith("今天天气")


# ---------- 翻页 ----------
def test_pagination(ime):
    p0, _, more0 = ime.suggest("shi", [], 9, 0)
    p1, _, more1 = ime.suggest("shi", [], 9, 1)
    p2, _, more2 = ime.suggest("shi", [], 9, 2)
    assert len(p0) == 9 and len(p1) == 9
    assert more0 is True and more1 is True
    assert set(p0).isdisjoint(set(p1))
    assert set(p1).isdisjoint(set(p2))
    assert isinstance(more2, bool)


def test_page_beyond_returns_empty(ime):
    cands, _, more = ime.suggest("nihao", [], 9, 99)
    assert cands == []
    assert more is False


def test_partial_input_has_candidates(ime):
    cands, partial, _ = ime.suggest("niha", [], 9, 0)
    assert cands[0] == "你好"
    cands, partial, _ = ime.suggest("nihao", [], 9, 0)
    assert partial == ["ni"]


# ---------- 候选长度/纯文本约束 ----------
@pytest.mark.parametrize("py", [
    "woyaochifan", "jintiantianqibucuo", "zhonghuarenmingongheguo",
    "zheshiyigeceshi", "shanghaishizhongguozuidadechengshi",
])
def test_candidates_length_and_text(ime, py):
    cands, _, _ = ime.suggest(py, [], 9, 0)
    assert cands
    for c in cands:
        raw = c.encode("utf-8")
        assert len(raw) <= MAX_CAND_BYTES == 60
        assert not any(ch.isspace() for ch in c)
        # 必须是完整 UTF-8（encode/decode 往返不炸；不会切出半截多字节字符）
        assert raw.decode("utf-8") == c


def test_sanitize_candidate_truncates_on_char_boundary():
    # 7 个汉字 = 21B，截到 60B 上限内不截断
    assert sanitize_candidate("中华人民共和国") == "中华人民共和国"
    # 30 个汉字 = 90B，截到 60B = 前 20 个完整汉字（不切半截多字节）
    text = "字" * 30
    out = sanitize_candidate(text)
    assert len(out.encode("utf-8")) == 60
    assert out == "字" * 20
    # 含空白/控制字符的候选直接丢弃
    assert sanitize_candidate("你 好") is None
    assert sanitize_candidate("") is None
    assert sanitize_candidate("你\n好") is None


# ---------- ctx 上下文 ----------
def test_ctx_improves_first_choice(ime):
    c0, _, _ = ime.suggest("fan", [], 9, 0)
    c1, _, _ = ime.suggest("fan", ["吃"], 9, 0)
    assert c0[0] == "反"  # 无上下文时 反/饭 接近
    assert c1[0] == "饭"  # 吃饭是词典词


def test_ctx_keeps_sentence_first_choice(ime):
    cands, _, _ = ime.suggest("tianqi", ["今天"], 9, 0)
    assert cands[0] == "天气"


# ---------- 性能（本机 ≤50ms） ----------
def test_local_latency_under_50ms(ime):
    inputs = ["woyaochifan", "jintiantianqibucuo", "niha", "shi", "zhongguorenmin"]
    for py in inputs:
        t0 = time.perf_counter()
        ime.suggest(py, [], 9, 0)
        dt_ms = (time.perf_counter() - t0) * 1000
        assert dt_ms < 50, f"{py} 耗时 {dt_ms:.1f}ms > 50ms"


def test_validate_py_rules(ime):
    from app.errors import GwError

    with pytest.raises(GwError):
        ime.suggest("ni3hao", [], 9, 0)
    with pytest.raises(GwError):
        ime.suggest("a" * 41, [], 9, 0)
    cands, _, _ = ime.suggest("", [], 9, 0)
    assert cands == []
