#!/usr/bin/env python3
"""ds_lint —— 设计系统 v2 静态护栏（阶段 3-A，docs/design_system_v2.md §6.2-B）

只用 Python 3 标准库，做 grep 级静态检查，输出违规清单。

检查项（来源：设计文档 §6.2-B 1~7 与审计 10 号报告）：
  [C1] 裸 hex 色值：ui_*.c 里出现 0xRRGGBB 且不在 ui_ds.c / ui_theme.h
       → 违规（应改用 ui_theme.h 令牌；画布像素 buffer 等需登记豁免）。
  [C2] 直接 lv_style_set_*：ui_*.c 里绕过 ui_ds/ui_theme 自建样式对象
       → 警告（应走 ui_ds 工厂或 ui_theme 令牌）。
  [C3] 可点击控件高度 < 40：lv_obj_set_size/set_height 的数值高度 <40
       → 警告（豁免：ui_kbd.c 键帽 34~36、ui_ds_btn_bar_at 24~39 豁免带、
         tab 钮 32 既有口径；豁免项单列，不计违规）。
  [C4] 直接引用 lv_font_*（无 UI_FONT_* 令牌体系）
       → 警告（应经 ui_ds 标签/按钮；ui_ds.c 组件内部除外）。

用法：
    python3 tools/ds_lint.py                # 审计全部 ui_*.c，只报告（exit 0）
    python3 tools/ds_lint.py --strict       # 有任一违规/警告即 exit 1
    python3 tools/ds_lint.py ui_media.c     # 只审计指定文件（可多个，路径或文件名）
    python3 tools/ds_lint.py --strict ui_media.c ui_files.c

退出码：0 = 通过（或默认只报告）；1 = --strict 下发现违规/警告；2 = 参数/路径错误。
注意：本脚本【不接入构建】（避免阻塞编译），建议接 CI 或提交前钩子，
      接入方式见 docs/audit/33_修复_ui_ds护栏与media迁移.md。
"""

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC_DIR = ROOT / "src/TuyaOpen/apps/t5_terminal/src"

# 组件/令牌自身：允许出现 hex 与直接 lv_style_set_/lv_font_*
COMPONENT_FILES = {"ui_ds.c"}

# [C1] 裸 hex 豁免登记表：{(文件名, 匹配正则): 理由}
# 目前为空：media 相机画布底已收编为 ui_theme.h 的 UI_COL_CANVAS 令牌。
# 若未来确有"画布像素 buffer"类必须字面量（设计文档 §6.2-B1 允许登记），
# 在此追加条目，格式示例：
#   HEX_EXEMPT = {
#       ("ui_term.c", r"0x001122"): "term 画布像素 buffer（§6.2-B1 登记豁免）",
#   }
HEX_EXEMPT = {}

# [C3] 整文件高度豁免：文件名 → 理由
HEIGHT_FILE_EXEMPT = {
    "ui_kbd.c": "键盘键帽 34~36（指法密度，既有批准口径）",
    "ui_ds.c": "组件内部既有豁免（行内删钮 40x26、徽标 12、自测壳）",
}

# [C3] tab 钮 32 高既有口径（审计 10 号 §6.2 豁免清单）
HEIGHT_VALUE_EXEMPT = {
    ("ui_app.c", 32): "tab 钮 32 高（既有批准口径）",
}

HEX_RE = re.compile(r"0x[0-9A-Fa-f]{6}\b")
STYLE_SET_RE = re.compile(r"\blv_style_set_[A-Za-z0-9_]*\s*\(")
FONT_RE = re.compile(r"\blv_font_[A-Za-z0-9_]+")
SIZE_RE = re.compile(r"\blv_obj_set_size\s*\(\s*[^,()]+(?:\([^)]*\))?\s*,\s*([^,]+?)\s*,\s*([^)]+?)\s*\)")
HEIGHT_RE = re.compile(r"\blv_obj_set_height\s*\(\s*[^,()]+(?:\([^)]*\))?\s*,\s*([^)]+?)\s*\)")
BAR_RE = re.compile(r"\bui_ds_btn_bar_at\s*\(")
BTN_CTX_RE = re.compile(r"(?i)btn|button|cell|key|tab|item|row|sw|slider|click")

COMMENT_RE = re.compile(r"/\*.*?\*/|//[^\n]*", re.S)


def strip_comments(text: str) -> str:
    """把注释替换为等量换行（保行号），避免注释里的 hex/示例触发误报。"""
    def repl(m):
        return "\n" * m.group(0).count("\n")
    return COMMENT_RE.sub(repl, text)


def parse_int(expr: str):
    expr = expr.strip()
    if not re.fullmatch(r"-?\d+", expr):
        return None
    return int(expr)


def split_args(argstr: str):
    """按顶层逗号切分实参（括号/字符串内逗号不切）。"""
    out, depth, cur, instr, esc = [], 0, [], False, False
    for ch in argstr:
        if instr:
            cur.append(ch)
            if esc:
                esc = False
            elif ch == "\\":
                esc = True
            elif ch == '"':
                instr = False
            continue
        if ch == '"':
            instr = True
            cur.append(ch)
        elif ch in "([":
            depth += 1
            cur.append(ch)
        elif ch in ")]":
            depth -= 1
            cur.append(ch)
        elif ch == "," and depth == 0:
            out.append("".join(cur).strip())
            cur = []
        else:
            cur.append(ch)
    if cur:
        out.append("".join(cur).strip())
    return out


def scan_call(text: str, open_paren_idx: int) -> str:
    """从 '(' 起截取到匹配的 ')'，返回括号内实参串。"""
    depth, instr, esc = 0, False, False
    for i in range(open_paren_idx, len(text)):
        ch = text[i]
        if instr:
            if esc:
                esc = False
            elif ch == "\\":
                esc = True
            elif ch == '"':
                instr = False
            continue
        if ch == '"':
            instr = True
        elif ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
            if depth == 0:
                return text[open_paren_idx + 1:i]
    return ""


def audit_file(path: Path):
    """返回 (violations, warnings, exemptions)：元素 = (检查项, 行号, 说明)。"""
    raw = path.read_text(encoding="utf-8", errors="replace")
    text = strip_comments(raw)
    name = path.name
    violations, warnings, exemptions = [], [], []
    offset = 0
    # 逐行扫描（对跨行调用另做全文扫描）
    for lineno, line in enumerate(text.splitlines(), 1):
        for m in HEX_RE.finditer(line):
            key = (name, m.group(0))
            if key in HEX_EXEMPT:
                exemptions.append(("C1", lineno, f"{m.group(0)}（{HEX_EXEMPT[key]}）"))
            else:
                violations.append(("C1", lineno, f"裸 hex 色值 {m.group(0)}（应改用 ui_theme.h 令牌）"))
        if STYLE_SET_RE.search(line) and name not in COMPONENT_FILES:
            warnings.append(("C2", lineno, "直接 lv_style_set_*（应走 ui_ds 工厂 / ui_theme 令牌）"))
        if FONT_RE.search(line) and name not in COMPONENT_FILES:
            for fm in FONT_RE.finditer(line):
                warnings.append(("C4", lineno, f"直接引用 {fm.group(0)}（应经 ui_ds 标签/按钮）"))

    # [C3] 高度（可能跨行，全文扫描 + 换算行号）
    def lineno_of(idx: int) -> int:
        return text.count("\n", 0, idx) + 1

    for m in SIZE_RE.finditer(text):
        h = parse_int(m.group(2))
        if h is None or h >= 40:
            continue
        ctx = text[max(0, m.start() - 80):m.start()]
        _report_height(name, lineno_of(m.start()), h, ctx, violations, warnings, exemptions)

    for m in HEIGHT_RE.finditer(text):
        h = parse_int(m.group(1))
        if h is None or h >= 40:
            continue
        ctx = text[max(0, m.start() - 80):m.start()]
        _report_height(name, lineno_of(m.start()), h, ctx, violations, warnings, exemptions)

    # ui_ds_btn_bar_at 的 h 是"豁免带"申请：24~39 记入豁免清单（非违规）
    for m in BAR_RE.finditer(text):
        args = split_args(scan_call(text, m.end() - 1))
        if len(args) < 5:
            continue
        h = parse_int(args[4])
        if h is None:
            continue
        ln = lineno_of(m.start())
        if 24 <= h < 40:
            exemptions.append(("C3", ln, f"ui_ds_btn_bar_at h={h}（信息条/键条豁免带，已批准场景）"))
        elif h < 24:
            violations.append(("C3", ln, f"ui_ds_btn_bar_at h={h} < 24（低于豁免带下限）"))

    return violations, warnings, exemptions


def _report_height(name, ln, h, ctx, violations, warnings, exemptions):
    if name in HEIGHT_FILE_EXEMPT:
        exemptions.append(("C3", ln, f"h={h}（{HEIGHT_FILE_EXEMPT[name]}）"))
        return
    if (name, h) in HEIGHT_VALUE_EXEMPT:
        exemptions.append(("C3", ln, f"h={h}（{HEIGHT_VALUE_EXEMPT[(name, h)]}）"))
        return
    kind = "可点击控件" if BTN_CTX_RE.search(ctx) else "控件（疑似不可点，待人工复核）"
    warnings.append(("C3", ln, f"{kind}高度 h={h} < 40（UI_TOUCH_MIN）"))


CHECK_NAMES = {
    "C1": "裸 hex 色值",
    "C2": "直接 lv_style_set_*",
    "C3": "控件高度 < 40px",
    "C4": "直接引用 lv_font_*",
}


def resolve_targets(args):
    if not args:
        return sorted(SRC_DIR.glob("ui_*.c"))
    targets = []
    for a in args:
        p = Path(a)
        if not p.is_absolute():
            cand = SRC_DIR / a
            p = cand if cand.exists() else p
        if not p.exists():
            print(f"[ds-lint] 文件不存在：{a}", file=sys.stderr)
            return None
        targets.append(p)
    return targets


def main(argv=None):
    ap = argparse.ArgumentParser(description="设计系统静态护栏（§6.2-B）")
    ap.add_argument("files", nargs="*", help="待审计文件（默认全部 ui_*.c）")
    ap.add_argument("--strict", action="store_true", help="发现违规/警告即 exit 1")
    ap.add_argument("--summary", action="store_true", help="只输出汇总计数")
    args = ap.parse_args(argv)

    if not SRC_DIR.is_dir():
        print(f"[ds-lint] 源码目录不存在：{SRC_DIR}", file=sys.stderr)
        return 2
    targets = resolve_targets(args.files)
    if targets is None:
        return 2

    total_v = total_w = total_e = 0
    per_file = []
    for p in targets:
        v, w, e = audit_file(p)
        total_v += len(v)
        total_w += len(w)
        total_e += len(e)
        per_file.append((p, v, w, e))
        if args.summary:
            continue
        rel = p.name
        if not (v or w or e):
            print(f"[ds-lint] {rel}: 全绿")
            continue
        print(f"\n[ds-lint] {rel}: 违规 {len(v)} / 警告 {len(w)} / 豁免 {len(e)}")
        for tag, ln, msg in v:
            print(f"  VIOLATION {tag}({CHECK_NAMES[tag]}) :{ln}: {msg}")
        for tag, ln, msg in w:
            print(f"  WARN      {tag}({CHECK_NAMES[tag]}) :{ln}: {msg}")
        for tag, ln, msg in e:
            print(f"  EXEMPT    {tag}({CHECK_NAMES[tag]}) :{ln}: {msg}")

    print("\n===== ds-lint 汇总 =====")
    for tag in ("C1", "C2", "C3", "C4"):
        vc = sum(1 for _, v, _, _ in per_file for t, _, _ in v if t == tag)
        wc = sum(1 for _, _, w, _ in per_file for t, _, _ in w if t == tag)
        ec = sum(1 for _, _, _, e in per_file for t, _, _ in e if t == tag)
        print(f"  {tag} {CHECK_NAMES[tag]}: 违规 {vc} / 警告 {wc} / 豁免 {ec}")
    print(f"  文件数 {len(targets)}；合计 违规 {total_v} / 警告 {total_w} / 豁免 {total_e}")

    bad = total_v + total_w
    if args.strict and bad:
        print(f"[ds-lint] --strict：发现 {bad} 项问题，exit 1")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())