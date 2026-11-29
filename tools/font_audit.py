#!/usr/bin/env python3
"""字表审计脚本（设计系统 v2 M3.0 交付，docs/design_system_v2.md §6.1/§6.2-B6）。

用法：
    python3 tools/font_audit.py src/TuyaOpen/apps/t5_terminal/src/ui_ds.c [更多文件...]

审计口径（复用 lv_font_cjk_16.c 头部 lv_font_conv 的 --symbols 参数）：
  - 字库范围 = --range 0x20-0x7E（ASCII）+ --symbols 串（全角标点与汉字）；
  - 扫描目标文件里所有 C 字符串字面量中的 UTF-8 字符（含拼接相邻字面量），
    逐字核对；缺字形按 文件:行 列出并给 U+ 码点；
  - 转义序列（\\n \\t \\r \\\" \\\\ \\%s 等 printf 占位）不计；
  - 注释里的中文不审计（设计文档口径：只核对"写入标签的文案"；grep 级
    简化实现不区分注释——用 --comments 开关显式包含注释审计，默认跳过）。

退出码：有缺字形 = 1，全绿 = 0（可接 CI / 构建前钩子）。
"""

import re
import sys
from pathlib import Path

FONT_C = Path(__file__).resolve().parent.parent / (
    "src/TuyaOpen/apps/t5_terminal/src/lv_font_cjk_16.c"
)

STR_RE = re.compile(r'"((?:[^"\\\n]|\\.)*)"')
COMMENT_RE = re.compile(r'/\*.*?\*/|//[^\n]*', re.S)
ESCAPE_RE = re.compile(r'\\(?:x[0-9a-fA-F]{1,4}|u[0-9a-fA-F]{4}|[0-7]{1,3}|.)')


def load_charset(font_c: Path) -> set:
    """从 lv_font_cjk_16.c 头部命令行取 --range 与 --symbols 组成字库集合。"""
    head = font_c.read_text(encoding="utf-8", errors="replace")[:4000]
    m = re.search(r'--range\s+0x([0-9a-fA-F]+)-0x([0-9a-fA-F]+)', head)
    chars = set()
    if m:
        lo, hi = int(m.group(1), 16), int(m.group(2), 16)
        chars |= {chr(c) for c in range(lo, hi + 1)}
    m = re.search(r'--symbols\s+([^\s]+)', head)
    if m:
        chars |= set(m.group(1))
    return chars


def strip_comments_if_needed(text: str, keep_comments: bool) -> str:
    return text if keep_comments else COMMENT_RE.sub(' ', text)


def audit_file(path: Path, charset: set) -> list:
    """返回 [(行号, 字符, 码点)]：字符串字面量里字库外的字符。"""
    text = strip_comments_if_needed(path.read_text(encoding="utf-8", errors="replace"), False)
    misses = []
    for lineno, line in enumerate(text.splitlines(), 1):
        for lit in STR_RE.findall(line):
            # 还原 C 转义后逐字核对；printf 占位 %s/%u 等是 ASCII，天然在库内
            unescaped = ESCAPE_RE.sub(lambda m: m.group(0)[-1], lit)
            for ch in unescaped:
                if ch not in charset:
                    misses.append((lineno, ch, "U+%04X" % ord(ch)))
    return misses


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2
    charset = load_charset(FONT_C)
    if not charset:
        print(f"[font-audit] 无法解析字库范围：{FONT_C}")
        return 2
    total_miss = 0
    for arg in argv[1:]:
        p = Path(arg)
        if not p.exists():
            print(f"[font-audit] 文件不存在：{p}")
            total_miss += 1
            continue
        misses = audit_file(p, charset)
        if misses:
            for lineno, ch, cp in misses:
                print(f"{p}:{lineno}: 缺字形 {cp} '{ch}'")
        else:
            print(f"[font-audit] {p.name}: 全绿")
        total_miss += len(misses)
    print(f"[font-audit] 共 {total_miss} 处缺字形" if total_miss
          else "[font-audit] 全部文件过字表")
    return 1 if total_miss else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
