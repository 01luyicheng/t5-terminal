#!/usr/bin/env python3
"""
生成 24px 中文标题字体 lv_font_cjk_24.c。

用法：python3 tools/gen_font_cjk_24.py
产物：src/TuyaOpen/apps/t5_terminal/src/lv_font_cjk_24.c

正文用 16px 的 lv_font_cjk_16；这一套只给标签栏、页标题、分组名等大字用，
所以只收"界面词表"——应用源码字符串字面量里出现过的全部非 ASCII 字符，
再加 TITLE_EXTRA 里预先补充的标题用字。新增界面文案后重跑一次即可。

依赖：node / npx（lv_font_conv，首次运行会自动下载）。
字体：Noto Sans SC Regular（与 16px 正文字体同一家族，取自 SDK 自带的 LVGL 测试字体）。
"""

import glob
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, "src/TuyaOpen/apps/t5_terminal/src")
FONT = os.path.join(
    ROOT, "src/TuyaOpen/src/liblvgl/v9/lvgl/tests/src/test_files/fonts/noto/NotoSansSC-Regular.ttf"
)
OUT = os.path.join(SRC, "lv_font_cjk_24.c")

# 计划用作标题/标签、但当前源码里还没出现的字。先加进来，再在界面里用
TITLE_EXTRA = "首页设置网络显示声音安全关于助手登录远程终端生活工具"


def ui_chars():
    """源码字符串字面量里的全部非 ASCII 字符（字体文件自身除外）"""
    chars = set()
    for path in glob.glob(os.path.join(SRC, "*.c")) + glob.glob(os.path.join(SRC, "*.h")):
        if os.path.basename(path).startswith("lv_font"):
            continue
        with open(path, encoding="utf-8", errors="ignore") as f:
            text = f.read()
        for m in re.finditer(r'"((?:[^"\\]|\\.)*)"', text):
            chars.update(c for c in m.group(1) if ord(c) > 0x7E)
    return chars


def main():
    if not os.path.isfile(FONT):
        sys.exit("找不到字体文件：%s" % FONT)
    symbols = "".join(sorted(ui_chars() | set(TITLE_EXTRA)))
    cmd = [
        "npx", "--yes", "lv_font_conv",
        "--font", FONT, "--size", "24", "--bpp", "2",
        "--format", "lvgl", "--no-compress",
        "-r", "0x20-0x7E", "--symbols", symbols,
        "-o", OUT,
    ]
    print("字表 %d 个非 ASCII 字符" % len(symbols))
    subprocess.run(cmd, check=True, cwd=ROOT)
    print("已生成 %s（%d 字节）" % (OUT, os.path.getsize(OUT)))


if __name__ == "__main__":
    main()
