#!/usr/bin/env python3
"""ci_ds_lint_gate —— 把 ds_lint 的汇总输出变成 CI 退出码。

为什么需要它：tools/ds_lint.py 默认模式无论有多少违规都 exit 0（只有 --strict 才非零），
而 --strict 会把 37 条存量 C3/C4 警告也算进去，CI 会常红。这里只认"违规数"。

用法（CI 里）：
    python3 tools/ds_lint.py --summary | tee /tmp/ds_lint.txt
    python3 tools/ci_ds_lint_gate.py /tmp/ds_lint.txt

也可以不给参数，直接从 stdin 读：
    python3 tools/ds_lint.py --summary | python3 tools/ci_ds_lint_gate.py

退出码：0 = 违规 0；1 = 有违规或输出无法解析。
"""

import re
import sys
from pathlib import Path

SUMMARY_RE = re.compile(r"合计\s*违规\s*(\d+)")


def main(argv):
    if len(argv) > 1:
        text = Path(argv[1]).read_text(encoding="utf-8", errors="replace")
    else:
        text = sys.stdin.read()

    m = SUMMARY_RE.search(text)
    if not m:
        print("[ci] 无法从 ds_lint 输出解析违规数（输出格式变了？），按失败处理", file=sys.stderr)
        return 1

    violations = int(m.group(1))
    print(f"[ci] ds_lint 违规 {violations}")
    if violations:
        print("[ci] 设计系统护栏出现违规（C1 裸 hex 等），明细见上一步输出", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
