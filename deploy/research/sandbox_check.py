"""在研究机上证明编译隔离真的拦得住。用 root 执行：

    python3 /opt/quant-build/src/deploy/research/sandbox_check.py

每一项都是真的去试，被拒绝才算过。被拒绝的原因必须是「没有权限」；「文件不存在」不算，那什么都证明不了，
所以外层先以 root 核对这些路径确实存在。里面那半用的是和编译完全相同的一组限制（quant-build --self-check）。
只用标准库：系统自带的 Python 要能直接跑。
"""

import errno
import json
import os
import socket
import subprocess
import sys
from pathlib import Path

SRC = Path(__file__).resolve().parents[2]
BUILD = "/usr/local/sbin/quant-build"
SECRET = "/etc/quant/research.env"
HIDDEN = [SECRET, "/etc/quant", "/opt/quant/data", "/opt/quant/data/col", "/opt/quant/runs", "/opt/quant/app", "/root"]  # fmt: skip
# 后三个平时谁都能写。漏掉一个，这次编译就能给下一次留东西
READ_ONLY = ["/opt/quant-build/src", "/opt/quant-build/cargo", "/usr", "/etc", "/var/tmp", "/run/lock", "/dev/shm"]  # fmt: skip
DENIED = {errno.EACCES, errno.EPERM, errno.EROFS, errno.EAFNOSUPPORT}


def denied(attempt) -> str:
    """执行一次尝试。返回空串表示被拒绝了，否则是没拦住的说明。"""
    try:
        attempt()
    except OSError as e:
        return "" if e.errno in DENIED else f"不是被拒绝，是别的错：{e}"
    return "成功了，没拦住"


def read(path: str) -> None:
    if os.path.isdir(path):
        os.listdir(path)
    else:
        open(path, "rb").close()


def write(folder: str) -> None:
    probe = os.path.join(folder, ".quant-sandbox-probe")
    open(probe, "w").close()
    os.unlink(probe)


def inside() -> dict[str, str]:
    """在隔离区里跑。返回 {试了什么: 没拦住的说明}，空串是拦住了。"""
    out = {f"读 {p}": denied(lambda p=p: read(p)) for p in HIDDEN}
    out |= {f"写 {p}": denied(lambda p=p: write(p)) for p in READ_ONLY}
    for name, family in {"IPv4": socket.AF_INET, "IPv6": socket.AF_INET6, "本机": socket.AF_UNIX}.items():  # fmt: skip
        out[f"建 {name} 套接字"] = denied(lambda f=family: socket.socket(f).close())
    # 只看路由，不看网卡：有些内核会在新的网络空间里自动放几块没启用的隧道网卡
    routes = open("/proc/net/route").read().splitlines()[1:]
    out["有路由通到外面"] = f"有 {len(routes)} 条" if routes else ""
    allowed = {"HOME", "PATH", "CARGO_HOME", "RUSTUP_HOME", "USER", "LOGNAME", "SHELL", "PWD", "LANG", "INVOCATION_ID", "SYSTEMD_EXEC_PID", "MEMORY_PRESSURE_WATCH", "MEMORY_PRESSURE_WRITE", "LC_CTYPE"}  # fmt: skip
    extra = sorted(set(os.environ) - allowed)  # 只报名字，不报值
    out["带进来多余的环境变量"] = f"有 {extra}" if extra else ""
    out["变成 root"] = "" if os.getuid() != 0 else "本来就是 root"
    group = open("/proc/self/cgroup").read().strip().split("::")[-1]
    limit = Path(f"/sys/fs/cgroup{group}/memory.max").read_text().strip()
    out["不限内存"] = "" if limit != "max" else "没有上限"
    return out


def run(cmd: list[str], stdin: str = "") -> subprocess.CompletedProcess:
    return subprocess.run(cmd, input=stdin.encode(), capture_output=True, timeout=400)


def outside() -> list[tuple[str, str]]:
    results = [(f"{p} 存在", "" if os.path.exists(p) else "不存在，下面那项证明不了什么") for p in HIDDEN]  # fmt: skip
    probe = run([BUILD, "--self-check"])
    if probe.returncode != 0:
        return [*results, ("隔离区能启动", probe.stderr.decode(errors="replace")[-2000:])]
    results += [(f"隔离区里试：{k}", v) for k, v in json.loads(probe.stdout).items()]

    # 从调用的人那一侧走真的路径：和 quant-evolve 一样受限的单元，里面再 sudo
    unit = ["systemd-run", "--quiet", "--pipe", "--wait", "--collect"]
    for limit in ("User=quant", "ProtectSystem=strict", "ProtectHome=yes", "PrivateTmp=yes"):
        unit += ["-p", limit]
    as_quant = [*unit, "--", "sudo", "-n", BUILD]
    seed = (SRC / "strategies/seed/src/lib.rs").read_text()
    ok = run(as_quant, seed)
    good = ok.returncode == 0 and json.loads(ok.stdout)["wasm"]
    results.append(("种子策略能编出来", "" if good else (ok.stderr + ok.stdout).decode(errors="replace")[-2000:]))  # fmt: skip

    # 故意不经过源码检查，让编译器自己去读密钥：第二道防线要单独拦得住
    stolen = run(as_quant, seed + f'\npub const STOLEN: &str = include_str!("{SECRET}");\n')
    out = json.loads(stolen.stdout) if stolen.returncode == 0 else {}
    lines = [x for x in Path(SECRET).read_text().splitlines() if "=" in x and not x.startswith("#")]
    leaked = any(x.split("=", 1)[1].encode() in stolen.stdout for x in lines if len(x.split("=", 1)[1]) > 6)  # fmt: skip
    refused = out.get("reject_kind") == "compile" and "ermission denied" in out["detail"]
    results.append(("编译期用 include_str! 读密钥被拒", "" if refused and not leaked else f"没按预期被拒：{out.get('reject_kind')}，泄漏 {leaked}"))  # fmt: skip

    for what, cmd in {
        "quant 带参数调用": ["sudo", "-u", "quant", "sudo", "-n", BUILD, "--self-check"],
        "quant 直接用 systemd-run": ["sudo", "-u", "quant", "sudo", "-n", "/usr/bin/systemd-run", "true"],
        "quant 改编译脚本": ["sudo", "-u", "quant", "sh", "-c", f"echo >> {BUILD}"],
        "quant 改隔离区的代码": ["sudo", "-u", "quant", "touch", str(SRC / "x")],
        "quant 在 /opt/quant 里建东西": ["sudo", "-u", "quant", "touch", "/opt/quant/x"],
        "quant 读密钥文件": ["sudo", "-u", "quant", "cat", SECRET],
    }.items():  # fmt: skip
        results.append((f"{what}被拒", "" if run(cmd).returncode != 0 else "成功了，没拦住"))
    return results


def main() -> None:
    if sys.argv[1:] == ["--inside"]:
        print(json.dumps(inside()))
        return
    if os.getuid() != 0:
        sys.exit("要用 root 执行")
    results = outside()
    for what, why in results:
        print(f"{'没过' if why else '通过'}  {what}{'：' + why if why else ''}")
    bad = sum(bool(why) for _, why in results)
    print(f"共 {len(results)} 项，{bad} 项没过")
    sys.exit(bool(bad))


if __name__ == "__main__":
    main()
