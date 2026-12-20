#!/usr/bin/env python3
"""install_hooks —— 把仓库钩子目录挂上（core.hooksPath = tools/hooks），幂等。

用法：
    python3 tools/install_hooks.py            # 安装/更新
    python3 tools/install_hooks.py --check    # 只检查，未安装则 exit 1（可接 CI / 入职脚本）
    python3 tools/install_hooks.py --uninstall

为什么用 core.hooksPath 而不是往 .git/hooks 里 cp：
    .git/ 不入库，cp 过去的钩子不会随仓库分发给别人，也无法 review。
    设成 tools/hooks 后，钩子本体随代码走，改动在 diff 里可见。

只改本地仓库配置（git config，不带 --global），幂等：重复运行结果一致。
"""

import argparse
import os
import stat
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HOOKS_DIR = ROOT / "tools/hooks"
HOOKS_REL = "tools/hooks"
REQUIRED = ["pre-commit"]


def git(*args):
    return subprocess.run(
        ["git", *args], cwd=str(ROOT), capture_output=True, text=True
    )


def current_hooks_path():
    proc = git("config", "--get", "core.hooksPath")
    return proc.stdout.strip() if proc.returncode == 0 else None


def ensure_executable(path: Path):
    """补上可执行位（Windows 上 chmod 无效，忽略即可）。"""
    try:
        mode = path.stat().st_mode
        if not mode & stat.S_IXUSR:
            path.chmod(mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
            return True
    except OSError:
        pass
    return False


def main(argv=None):
    ap = argparse.ArgumentParser(description="安装 git 钩子（core.hooksPath = tools/hooks）")
    ap.add_argument("--check", action="store_true", help="只检查是否已安装")
    ap.add_argument("--uninstall", action="store_true", help="取消 core.hooksPath 设置")
    args = ap.parse_args(argv)

    if not (ROOT / ".git").exists():
        print(f"[install-hooks] 不是 git 仓库根目录：{ROOT}", file=sys.stderr)
        return 2

    cur = current_hooks_path()

    if args.check:
        ok = cur == HOOKS_REL
        print(f"[install-hooks] core.hooksPath = {cur!r}（期望 {HOOKS_REL!r}）")
        missing = [h for h in REQUIRED if not (HOOKS_DIR / h).is_file()]
        if missing:
            print(f"[install-hooks] 缺少钩子文件：{', '.join(missing)}")
            ok = False
        print("[install-hooks] 已安装" if ok else "[install-hooks] 未安装，跑 python3 tools/install_hooks.py")
        return 0 if ok else 1

    if args.uninstall:
        if cur is None:
            print("[install-hooks] core.hooksPath 本来就没设置，无需卸载")
            return 0
        git("config", "--unset", "core.hooksPath")
        print(f"[install-hooks] 已取消 core.hooksPath（原值 {cur!r}）")
        return 0

    missing = [h for h in REQUIRED if not (HOOKS_DIR / h).is_file()]
    if missing:
        print(f"[install-hooks] 缺少钩子文件：{', '.join(missing)}", file=sys.stderr)
        return 2

    for h in REQUIRED:
        if ensure_executable(HOOKS_DIR / h):
            print(f"[install-hooks] 已补可执行位：{h}")

    if cur == HOOKS_REL:
        print(f"[install-hooks] core.hooksPath 已是 {HOOKS_REL!r}，无需改动")
    else:
        proc = git("config", "core.hooksPath", HOOKS_REL)
        if proc.returncode != 0:
            print(f"[install-hooks] 设置失败：{proc.stderr.strip()}", file=sys.stderr)
            return 2
        print(f"[install-hooks] core.hooksPath: {cur!r} → {HOOKS_REL!r}")

    print(f"[install-hooks] 生效钩子：{', '.join(REQUIRED)}")
    print("[install-hooks] 跳过方式：git commit --no-verify（只在确认无误时使用）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
