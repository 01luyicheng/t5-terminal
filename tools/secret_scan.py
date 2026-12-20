#!/usr/bin/env python3
"""secret_scan —— 机密泄漏扫描（pre-commit 钩子 + CI 共用，只用 Python 3 标准库）

为什么有这个脚本：本仓库曾把 Wi-Fi 口令、VNC 口令、公网/内网 IP 提交进历史，
后用 `git filter-repo` 重写历史清理。脚本负责"以后别再犯"，不负责"已经犯过的"。

用法：
    python3 tools/secret_scan.py --staged     # pre-commit：只扫 git diff --cached 的新增行
    python3 tools/secret_scan.py --all        # CI：扫当前工作区全部被跟踪文件
    python3 tools/secret_scan.py --history    # 一次性复核：扫 git rev-list --all 的全部 blob
    python3 tools/secret_scan.py --all --show-allowed   # 附带打印生效的白名单条目
    python3 tools/secret_scan.py --all --list-rules     # 只打印规则清单

    退出码：0 = 无失败项（警告不算失败）；1 = 有失败项；2 = 环境/参数错误。

规则编号（稳定，白名单按编号引用，勿随意改动）：
    R1-PRIVATE-KEY   私钥块：-----BEGIN ... PRIVATE KEY-----（含 RSA/EC/OPENSSH/PGP）
    R2-TOKEN         已知前缀令牌：sk-（整体长度 ≥ 20）、ghp_/gho_/ghu_/ghs_/ghr_、
                     github_pat_、AKIA…（AWS）、xox[baprs]-（Slack）
    R3-TUYA          涂鸦授权字段。命名惯例取自 SDK 示例
                     src/TuyaOpen/apps/tuya.ai/*/include/tuya_config.h：
                     TUYA_OPENSDK_UUID / TUYA_OPENSDK_AUTHKEY / license.uuid /
                     license.authkey / .productkey，以及 device_secret / local_key。
                     示例里的占位值形如 "uuidxxxxxxxxxxxxxxxx"、"keyxxxx…"，
                     本脚本据此放行（见 is_placeholder）。
    R4-PASSWD        疑似口令赋值：password|passwd|pwd|pass|token|secret|apikey|api_key
                     后跟 = 或 : 再跟长度 ≥ 6 的引号字符串；同时覆盖 C 宏形式
                     `#define X_PASS "…"`（宏名以 PASS/PASSWD/PWD/TOKEN/SECRET/APIKEY 结尾）。
                     值为占位符时放行（***、${…}、{{…}}、<…>、xxx、your-、example、
                     changeme、REDACTED、REMOVED 开头，或全同字符，或形如 uuidxxx…）。
                     仓库里 tal_kv 存储键名约定（宏名含 _KV_ 或以 KV_ 开头）不算口令，
                     例如 `#define GW_KV_TOKEN "gw_token"` 是 KV 键名而非令牌。
    R5-PRIVATE-IP    私有 IPv4：10/8、172.16/12、192.168/16 → 失败
    R6-PUBLIC-IP     公网 IPv4 → 默认"警告"；若同一行另有 R2/R3/R4 失败项则升级为失败。
                     放行：0.0.0.0、127/8、文档保留段（192.0.2/24、198.51.100/24、
                     203.0.113/24）、公共 DNS（8.8.8.8、1.1.1.1、223.5.5.5、9.9.9.9 等）。
    R7-SSH-TARGET    ssh/scp/sftp/rsync 行里带用户名的连接目标（user@host）。
                     主机名是占位符（***、<…>、…）或是文档保留段 IP 时放行。

白名单：tools/secret_scan.allow，每行一条，`#` 开头为注释：
    路径                 该文件的所有规则命中放行
    路径:规则编号        只放行该规则（推荐，收窄到最小范围）
    路径:规则编号:值前缀 只放行该规则且命中内容以"值前缀"开头的（最窄，用于历史示例值）
    以 `/` 结尾的路径    按前缀匹配（整个目录）
放行条目必须写原因（同一行 `#` 后写），否则 review 时无法判断是否过期。

扫描器自身文件内置免扫（写死在代码 SELF_EXEMPT_PATHS 里，不走 allow 文件）：
    仅 tools/secret_scan.py、tools/secret_scan.allow、tools/hooks/ 三项。
    原因：前两者必须包含规则字面量（10.0.0.0/8 这类私网前缀、白名单示例地址），
    必然自我命中；而用 allow 放行 allow 自己构成循环依赖（等于给机制开后门）。
    范围刻意不扩大到整个 tools/，tools/ 下其余文件照常扫描。

输出约定：命中内容一律打码，只显示前 4 个字符与长度，绝不回显整行原文
（避免扫描器自己变成泄漏源，例如 CI 日志）。
"""

import argparse
import ipaddress
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
ALLOW_FILE = ROOT / "tools/secret_scan.allow"

# 单文件/单 blob 扫描上限：超过就跳过并提示（字体表、ime 词典这类大文件扫了也没意义）
MAX_FILE_BYTES = 16 * 1024 * 1024

# 扫描器自身文件内置免扫（写死在代码里，不走 tools/secret_scan.allow）：
#   - tools/secret_scan.py   规则定义必须包含规则字面量（如 10.0.0.0/8、172.16.0.0/12、
#                            192.168.0.0/16），否则规则本身无法表达，必然自我命中；
#   - tools/secret_scan.allow 白名单里的示例地址（如 192.168.1.5）本身就是"要放行的值"；
#   - tools/hooks/           钩子脚本会提到扫描器路径与 --no-verify 提示语。
# 为什么不用 allow 文件放行：allow 文件自己也要被扫，用它放行它自己就是循环依赖
# （而且允许在 allow 里放行 allow，等于给整条机制开后门）。
# 范围刻意收窄到这三个路径，不要扩大到整个 tools/（tools/ 下其余文件照常扫描）。
SELF_EXEMPT_PATHS = (
    "tools/secret_scan.py",
    "tools/secret_scan.allow",
    "tools/hooks/",  # 以 / 结尾 = 目录前缀
)


def is_self_exempt(path: str) -> bool:
    """路径是否属于扫描器自身（内置免扫）。"""
    for p in SELF_EXEMPT_PATHS:
        if p.endswith("/"):
            if path.startswith(p):
                return True
        elif path == p:
            return True
    return False

# ---------------- 规则编号与说明 ----------------
R_PRIVKEY = "R1-PRIVATE-KEY"
R_TOKEN = "R2-TOKEN"
R_TUYA = "R3-TUYA"
R_PASSWD = "R4-PASSWD"
R_PRIVIP = "R5-PRIVATE-IP"
R_PUBIP = "R6-PUBLIC-IP"
R_SSH = "R7-SSH-TARGET"

RULE_ORDER = [R_PRIVKEY, R_TOKEN, R_TUYA, R_PASSWD, R_PRIVIP, R_PUBIP, R_SSH]

RULE_DESC = {
    R_PRIVKEY: "私钥块",
    R_TOKEN: "已知前缀令牌",
    R_TUYA: "涂鸦授权字段",
    R_PASSWD: "疑似口令赋值",
    R_PRIVIP: "私有 IPv4",
    R_PUBIP: "公网 IPv4",
    R_SSH: "ssh/scp 带用户名目标",
}

# ---------------- 正则 ----------------
PRIVKEY_RE = re.compile(r"-----BEGIN [A-Z0-9 ]*PRIVATE KEY(?: BLOCK)?-----")

# R2：前缀令牌。sk- 按"整体长度 ≥ 20"实现（前缀之后至少 17 个字符）
TOKEN_RES = [
    (re.compile(r"(?<![A-Za-z0-9])sk-[A-Za-z0-9_\-]{17,}"), "sk- 密钥"),
    (re.compile(r"(?<![A-Za-z0-9])(?:ghp|gho|ghu|ghs|ghr)_[A-Za-z0-9]{20,}"), "GitHub 令牌"),
    (re.compile(r"(?<![A-Za-z0-9])github_pat_[A-Za-z0-9_]{20,}"), "GitHub PAT"),
    (re.compile(r"(?<![A-Za-z0-9])AKIA[0-9A-Z]{16}(?![0-9A-Z])"), "AWS AccessKeyId"),
    (re.compile(r"(?<![A-Za-z0-9])xox[baprs]-[A-Za-z0-9\-]{10,}"), "Slack 令牌"),
]

# R3：涂鸦授权字段（字段名后接 = 或 : 再跟引号字符串）
TUYA_FIELD_RE = re.compile(
    r"(?<![A-Za-z0-9_])"
    r"(uuid|authkey|auth_key|productkey|product_key|local_key|localkey|"
    r"device_secret|dev_secret|psk_key)"
    r"(?![A-Za-z0-9_])[\"']?\s*[:=]\s*[\"']([^\"']{16,})[\"']",
    re.I,
)
# R3 宏形式：#define TUYA_OPENSDK_UUID "…"
TUYA_DEFINE_RE = re.compile(r"^\s*#\s*define\s+([A-Za-z_][A-Za-z0-9_]*)\s+[\"']([^\"']{16,})[\"']")
TUYA_DEFINE_WORDS = (
    "UUID", "AUTHKEY", "AUTH_KEY", "PRODUCT_KEY", "PRODUCTKEY",
    "LOCAL_KEY", "LOCALKEY", "DEVICE_SECRET", "DEV_SECRET",
)

# R4：疑似口令赋值。`["']?` 是为了兼容 JSON/YAML 的 "token": "…" 写法
PASSWD_RE = re.compile(
    r"(?<![A-Za-z0-9_])"
    r"(password|passwd|pwd|pass|token|secret|apikey|api_key)"
    r"(?![A-Za-z0-9_])[\"']?\s*[:=]\s*[\"']([^\"']{6,})[\"']",
    re.I,
)
DEFINE_RE = re.compile(r"^\s*#\s*define\s+([A-Za-z_][A-Za-z0-9_]*)\s+[\"']([^\"']{6,})[\"']")
PASSWD_SUFFIX = ("PASS", "PASSWD", "PWD", "TOKEN", "SECRET", "APIKEY", "API_KEY")

# R5/R6：IPv4 字面量。前后都排除字母数字与点，避免命中版本号（v1.2.3.4）与长串
IPV4_RE = re.compile(r"(?<![A-Za-z0-9_.])((?:\d{1,3}\.){3}\d{1,3})(?![\d.])")

DOC_NETS = [
    ipaddress.IPv4Network("192.0.2.0/24"),     # TEST-NET-1
    ipaddress.IPv4Network("198.51.100.0/24"),  # TEST-NET-2
    ipaddress.IPv4Network("203.0.113.0/24"),   # TEST-NET-3
]
# 任务口径的私有段：10/8、172.16/12、192.168/16
PRIVATE_NETS = [
    ipaddress.IPv4Network("10.0.0.0/8"),
    ipaddress.IPv4Network("172.16.0.0/12"),
    ipaddress.IPv4Network("192.168.0.0/16"),
]
# 公共 DNS / 保留地址：写进文档当"可达性示例"很正常，直接放行
PUBLIC_DNS = {
    "8.8.8.8", "8.8.4.4", "1.1.1.1", "1.0.0.1",
    "223.5.5.5", "223.6.6.6", "9.9.9.9", "149.112.112.112",
    "114.114.114.114", "180.76.76.76", "208.67.222.222", "119.29.29.29",
}

# R7：ssh/scp/sftp/rsync 命令里的 user@host
SSH_CMD_RE = re.compile(r"(?<![A-Za-z0-9_])(?:ssh|scp|sftp|rsync)(?![A-Za-z0-9_])")
USER_AT_HOST_RE = re.compile(
    r"(?<![A-Za-z0-9._%+\-])"
    r"([A-Za-z0-9._%+\-]+)@"
    r"((?:\d{1,3}\.){3}\d{1,3}|[A-Za-z0-9\-]+(?:\.[A-Za-z0-9\-]+)+|\*{2,}[^\s'\"]*)"
)

PLACEHOLDER_PREFIX = (
    "***", "${", "{{", "<", "xxx", "your-", "your_", "example",
    "changeme", "change_me", "change-me", "redacted", "removed",
    "todo", "fixme", "placeholder", "dummy", "sample",
)
PRINTF_RE = re.compile(r"%[-0-9.]*[sduvpx]")
# 全大写测试结论词：`? "PASS" : "FAIL(see above)"` 这类三元表达式常被当成 key: value
STATUS_WORD_RE = re.compile(r"^(?:PASS|FAIL|PARTIAL|ERROR|ERR|SKIP|NONE|OK|ON|OFF)\b")


# ---------------- 工具函数 ----------------
def mask(value: str) -> str:
    """打码：只保留前 4 个字符 + 长度。绝不回显整行。"""
    v = (value or "").strip()
    head = v[:4] if len(v) > 4 else v[:1]
    return f"{head}…({len(v)} 字符)"


def is_placeholder(value: str) -> bool:
    """判断值是否属于"占位符/非机密"：模板变量、示例值、全同字符等。"""
    s = value.strip()
    if not s:
        return True
    low = s.lower()
    if low.startswith(PLACEHOLDER_PREFIX):
        return True
    if len(set(s)) <= 2:  # ******、aaaaaa、000000
        return True
    if re.fullmatch(r"(?i)(uuid|key|dev|id)x{6,}", s):  # SDK 示例 "uuidxxxx…"、"keyxxxx…"
        return True
    if PRINTF_RE.search(s):  # "password= %s"
        return True
    if STATUS_WORD_RE.match(s):  # "PASS" / "FAIL(see above)" / "OK"
        return True
    if re.fullmatch(r"[*xX#.\-_ ]+", s):
        return True
    return False


def is_kv_key_name(macro: str) -> bool:
    """tal_kv 存储键名约定：*_KV_* / KV_*。值是键名，不是口令本身。"""
    up = macro.upper()
    return "_KV_" in up or up.startswith("KV_")


def ip_kind(ip_text: str):
    """把 IPv4 字面量分类。

    返回 'loopback' | 'doc' | 'private' | 'dns' | 'public' | 'reserved' | 'invalid'。
    'reserved' 是 224/4 组播 ~ 255/4 广播与保留块：本仓库里出现的基本是子网掩码
    （255.255.255.0）之类的数值，不当地址看。
    """
    try:
        addr = ipaddress.IPv4Address(ip_text)
    except ValueError:
        return "invalid"
    if addr.is_loopback or addr.is_unspecified:
        return "loopback"
    for net in DOC_NETS:
        if addr in net:
            return "doc"
    if addr.is_multicast or int(addr) >= 0xE0000000:  # 224/4 ~ 255/4
        return "reserved"
    if any(addr in net for net in PRIVATE_NETS):
        return "private"
    if addr.is_link_local:  # 169.254/16：链路本地，同样指向内网
        return "private"
    if str(addr) in PUBLIC_DNS:
        return "dns"
    return "public"


def looks_like_c_identifier(s: str) -> bool:
    """多词全小写 snake_case（gw_token、sess_list）—— 存储键名/常量名，不是口令。

    要求"至少一个下划线 + 全小写字母"，避免把 hunter2、abcd1234efgh 这类
    带数字的真口令当成标识符放过。
    """
    return bool(re.fullmatch(r"[a-z]+(?:_[a-z]+)+", s))


# ---------------- 单行扫描 ----------------
class Finding:
    """一条命中。level: 'fail' | 'warn'。raw 只用于白名单前缀比对，绝不打印。"""

    __slots__ = ("rule", "lineno", "masked", "note", "level", "raw")

    def __init__(self, rule, lineno, raw, note, level="fail"):
        self.rule = rule
        self.lineno = lineno
        self.raw = raw
        self.masked = mask(raw)
        self.note = note
        self.level = level

    def key(self):
        return (self.rule, self.lineno, self.masked, self.level)


def scan_line(line: str, lineno: int):
    """扫描一行，返回 Finding 列表（未过白名单）。"""
    out = []

    for m in PRIVKEY_RE.finditer(line):
        out.append(Finding(R_PRIVKEY, lineno, m.group(0), "私钥块"))

    for rx, note in TOKEN_RES:
        for m in rx.finditer(line):
            out.append(Finding(R_TOKEN, lineno, m.group(0), note))

    for m in TUYA_FIELD_RE.finditer(line):
        val = m.group(2)
        if not is_placeholder(val):
            out.append(Finding(R_TUYA, lineno, val, f"{m.group(1)} 字段"))

    m = TUYA_DEFINE_RE.match(line)
    if m and any(w in m.group(1).upper() for w in TUYA_DEFINE_WORDS):
        val = m.group(2)
        if not is_placeholder(val):
            out.append(Finding(R_TUYA, lineno, val, f"宏 {m.group(1)}"))

    for m in PASSWD_RE.finditer(line):
        val = m.group(2)
        if is_placeholder(val) or looks_like_c_identifier(val):
            continue
        out.append(Finding(R_PASSWD, lineno, val, f"{m.group(1)} 赋值"))

    m = DEFINE_RE.match(line)
    if m:
        macro, val = m.group(1), m.group(2)
        if (
            macro.upper().endswith(PASSWD_SUFFIX)
            and not is_kv_key_name(macro)
            and not is_placeholder(val)
            and not looks_like_c_identifier(val)
        ):
            out.append(Finding(R_PASSWD, lineno, val, f"宏 {macro}"))

    line_has_secret = any(f.level == "fail" for f in out)
    for m in IPV4_RE.finditer(line):
        kind = ip_kind(m.group(1))
        if kind == "private":
            out.append(Finding(R_PRIVIP, lineno, m.group(1), "私有地址段"))
        elif kind == "public":
            # 同一行已经有令牌/口令 → 这条公网 IP 就是泄漏的一部分，升级为失败
            level = "fail" if line_has_secret else "warn"
            note = "公网地址（与令牌/口令同行）" if line_has_secret else "公网地址（仅警告）"
            out.append(Finding(R_PUBIP, lineno, m.group(1), note, level))

    if SSH_CMD_RE.search(line):
        for m in USER_AT_HOST_RE.finditer(line):
            user, host = m.group(1), m.group(2)
            if host.startswith("***") or any(c in host for c in "<>…"):
                continue  # 已脱敏的占位主机
            kind = ip_kind(host)
            if kind == "doc":
                continue  # 文档保留段 IP，PORTS.md 这类操作手册本来就这么写
            if looks_like_c_identifier(host) and "." not in host:
                continue
            out.append(Finding(R_SSH, lineno, f"{user}@{host}", "带用户名的连接目标"))

    return out


# ---------------- 白名单 ----------------
class AllowList:
    """tools/secret_scan.allow：`路径` / `路径:规则编号` / `路径:规则编号:值前缀`。"""

    def __init__(self, path: Path):
        self.exact = {}   # 路径 -> [(规则编号 或 "*", 值前缀 或 None, 原因)]
        self.prefix = {}  # 目录前缀（含结尾 /）-> 同上
        self.raw = []
        if not path.exists():
            return
        for lineno, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            self.raw.append((lineno, line))
            body, _, reason = line.partition("#")
            body = body.strip()
            reason = reason.strip() or "(未写原因)"
            rule = "*"
            value_prefix = None
            # 规则编号形如 R4-PASSWD；其后可再跟一个 ':' + 值前缀
            m = re.search(r":(R\d+-[A-Z0-9\-]+)(?::(.*))?$", body)
            if m:
                rule = m.group(1)
                if m.group(2):
                    value_prefix = m.group(2)
                body = body[: m.start()]
            entry = (rule, value_prefix, reason)
            if body.endswith("/"):
                self.prefix.setdefault(body, []).append(entry)
            else:
                self.exact.setdefault(body, []).append(entry)

    @staticmethod
    def _match(entries, rule: str, value: str):
        for e_rule, prefix, reason in entries:
            if e_rule not in ("*", rule):
                continue
            if prefix is not None and not value.startswith(prefix):
                continue
            return reason
        return None

    def lookup(self, path: str, rule: str, value: str):
        """命中返回原因字符串，否则 None。value 是命中内容原文（只用于比对，不打印）。"""
        hit = self._match(self.exact.get(path, []), rule, value)
        if hit is not None:
            return hit
        for pre, entries in self.prefix.items():
            if path.startswith(pre):
                hit = self._match(entries, rule, value)
                if hit is not None:
                    return hit
        return None

    def used_entries(self):
        return self.raw


# ---------------- git 调用 ----------------
def git(args, input_bytes=None):
    cmd = ["git", "-c", "core.quotePath=false", *args]
    proc = subprocess.run(cmd, cwd=str(ROOT), input=input_bytes, capture_output=True)
    if proc.returncode != 0:
        raise RuntimeError(
            f"git {' '.join(args)} 失败：{proc.stderr.decode('utf-8', 'replace').strip()}"
        )
    return proc.stdout


def is_binary(data: bytes) -> bool:
    return b"\0" in data[:8000]


def decode(data: bytes) -> str:
    return data.decode("utf-8", "replace")


# ---------------- 三种模式 ----------------
def scan_staged(allow: AllowList):
    """--staged：解析 `git diff --cached -U0`，只扫新增行。"""
    diff = decode(git([
        "diff", "--cached", "--unified=0", "--no-color", "--no-ext-diff",
        "--diff-filter=ACMR", "-M",
    ]))
    findings = []
    cur = None
    lineno = 0
    for raw in diff.splitlines():
        if raw.startswith("+++ "):
            p = raw[4:].strip()
            if p == "/dev/null":
                cur = None
            else:
                cur = p[2:] if p.startswith("b/") else p
            continue
        if raw.startswith("@@"):
            m = re.search(r"\+(\d+)(?:,\d+)?", raw)
            lineno = int(m.group(1)) if m else 0
            continue
        if raw.startswith("+") and not raw.startswith("+++"):
            if cur and not is_self_exempt(cur):
                for f in scan_line(raw[1:], lineno):
                    if allow.lookup(cur, f.rule, f.raw) is None:
                        findings.append((cur, f))
            lineno += 1
        elif raw.startswith(" "):
            lineno += 1
    return findings, []


def scan_all(allow: AllowList):
    """--all：扫当前工作区全部被跟踪文件。"""
    names = decode(git(["ls-files", "-z"])).split("\0")
    findings = []
    skipped = []
    for name in names:
        if not name or is_self_exempt(name):
            continue
        p = ROOT / name
        try:
            size = p.stat().st_size
        except OSError:
            continue
        if size > MAX_FILE_BYTES:
            skipped.append((name, size))
            continue
        try:
            data = p.read_bytes()
        except OSError:
            continue
        if is_binary(data):
            continue
        for lineno, line in enumerate(decode(data).splitlines(), 1):
            for f in scan_line(line, lineno):
                if allow.lookup(name, f.rule, f.raw) is None:
                    findings.append((name, f))
    return findings, skipped


def scan_history(allow: AllowList):
    """--history：用 `git cat-file --batch` 流式扫 git rev-list --all 的全部 blob。

    同一 blob 可能挂在多个路径/多个提交下：按 sha 去重，路径取第一次出现的那条。
    """
    out = decode(git(["rev-list", "--objects", "--all"]))
    paths = {}
    for line in out.splitlines():
        sha, _, path = line.partition(" ")
        if len(sha) != 40:
            continue
        paths.setdefault(sha, path)

    findings = []
    skipped = []
    shas = list(paths)
    # 分批喂给 cat-file，避免 stdin 管道写满造成死锁
    CHUNK_BYTES = 32 * 1024
    i = 0
    while i < len(shas):
        batch, size = [], 0
        while i < len(shas) and size < CHUNK_BYTES:
            batch.append(shas[i])
            size += 41
            i += 1
        proc = subprocess.Popen(
            ["git", "cat-file", "--batch"], cwd=str(ROOT),
            stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        )
        try:
            proc.stdin.write(("\n".join(batch) + "\n").encode())
            proc.stdin.flush()
            for _sha in batch:
                header = proc.stdout.readline().decode("utf-8", "replace").strip()
                if not header:
                    break
                parts = header.split(" ")
                if len(parts) < 3:
                    continue  # "<sha> missing"
                obj_type, obj_size = parts[1], int(parts[2])
                if obj_type != "blob":
                    proc.stdout.read(obj_size + 1)
                    continue
                if obj_size > MAX_FILE_BYTES:
                    proc.stdout.read(obj_size + 1)
                    skipped.append((paths.get(parts[0], parts[0]), obj_size))
                    continue
                data = proc.stdout.read(obj_size)
                proc.stdout.read(1)  # 结尾换行
                if is_binary(data):
                    continue
                name = paths.get(parts[0]) or f"<blob {parts[0][:8]}>"
                if is_self_exempt(name):
                    continue
                for lineno, line in enumerate(decode(data).splitlines(), 1):
                    for f in scan_line(line, lineno):
                        if allow.lookup(name, f.rule, f.raw) is None:
                            findings.append((name, f))
        finally:
            try:
                proc.stdin.close()
            except Exception:
                pass
            proc.stdout.close()
            proc.wait()
    return findings, skipped


# ---------------- 输出 ----------------
def dedupe(findings):
    """同一 (路径, 规则, 行号, 打码值) 只报一次，附带出现次数（历史模式会重复）。"""
    seen = {}
    for path, f in findings:
        k = (path, f.rule, f.lineno, f.masked, f.level, f.note)
        seen[k] = seen.get(k, 0) + 1
    return sorted(
        seen.items(),
        key=lambda kv: (RULE_ORDER.index(kv[0][1]), kv[0][0], kv[0][2]),
    )


def report(findings, skipped, allow: AllowList, show_allowed: bool):
    rows = dedupe(findings)
    fails = [r for r in rows if r[0][4] == "fail"]
    warns = [r for r in rows if r[0][4] == "warn"]

    for (path, rule, lineno, masked, _level, note), cnt in fails:
        extra = f"（历史中出现 {cnt} 次）" if cnt > 1 else ""
        print(f"  FAIL  {rule:<15} {path}:{lineno}  {masked}  [{note}]{extra}")
    for (path, rule, lineno, masked, _level, note), cnt in warns:
        extra = f"（历史中出现 {cnt} 次）" if cnt > 1 else ""
        print(f"  WARN  {rule:<15} {path}:{lineno}  {masked}  [{note}]{extra}")

    if skipped:
        print("  （以下对象超过 %d MB，已跳过）" % (MAX_FILE_BYTES // 1024 // 1024))
        for name, size in skipped[:10]:
            print(f"    skip {name} ({size / 1024 / 1024:.1f} MB)")

    print("\n===== secret_scan 汇总 =====")
    for rule in RULE_ORDER:
        fc = sum(1 for r in fails if r[0][1] == rule)
        wc = sum(1 for r in warns if r[0][1] == rule)
        print(f"  {rule:<15} {RULE_DESC[rule]}: 失败 {fc} / 警告 {wc}")
    print(f"  白名单 {len(allow.used_entries())} 条（tools/secret_scan.allow）")
    if show_allowed:
        for lineno, line in allow.used_entries():
            print(f"    allow:{lineno}: {line}")
        print(f"  内置免扫 {len(SELF_EXEMPT_PATHS)} 条（扫描器自身，写死在代码里；只覆盖下列路径）")
        for p in SELF_EXEMPT_PATHS:
            print(f"    self-exempt: {p}")
    print(f"  合计 失败 {len(fails)} / 警告 {len(warns)}")
    return len(fails)


def main(argv=None):
    ap = argparse.ArgumentParser(
        description="机密泄漏扫描（pre-commit / CI 共用）",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=__doc__,
    )
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--staged", action="store_true", help="只扫 git diff --cached 的新增行（pre-commit）")
    g.add_argument("--all", action="store_true", help="扫当前工作区全部被跟踪文件（CI）")
    g.add_argument("--history", action="store_true", help="扫 git rev-list --all 的全部 blob（一次性复核）")
    g.add_argument("--list-rules", action="store_true", help="只打印规则清单后退出")
    ap.add_argument("--show-allowed", action="store_true", help="打印白名单条目")
    args = ap.parse_args(argv)

    if args.list_rules:
        for rule in RULE_ORDER:
            print(f"{rule:<15} {RULE_DESC[rule]}")
        return 0

    if not (ROOT / ".git").exists():
        print(f"[secret-scan] 不是 git 仓库：{ROOT}", file=sys.stderr)
        return 2

    allow = AllowList(ALLOW_FILE)
    try:
        if args.staged:
            mode = "staged"
            findings, skipped = scan_staged(allow)
        elif args.all:
            mode = "all"
            findings, skipped = scan_all(allow)
        else:
            mode = "history"
            findings, skipped = scan_history(allow)
    except RuntimeError as exc:
        print(f"[secret-scan] {exc}", file=sys.stderr)
        return 2

    print(f"[secret-scan] 模式 {mode}，仓库 {ROOT}")
    bad = report(findings, skipped, allow, args.show_allowed)

    if bad:
        print(
            f"\n[secret-scan] 失败 {bad} 项。请删除明文凭据后重试"
            "（详见 tools/secret_scan.allow 的写法与每行原因）。"
        )
        return 1
    print("\n[secret-scan] 通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())
