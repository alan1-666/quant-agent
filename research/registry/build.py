"""把一份策略源码编成 wasm 模块。

源码放进一个固定的工作区（策略 crate + 固定的外壳 crate），离线编译，再做模块检查。
工作区路径固定，所以同一台机器上同样的源码得到同样的字节。

设了环境变量 QUANT_BUILD_SANDBOX 时，cargo 不在本进程里跑，改由 deploy/research/quant-build 拉起一个受限的
systemd 单元，用另一个系统用户跑本文件的 main：读不到密钥和数据，连不了网。源码从标准输入进，结果从标准输出出，
命令行里没有任何参数。讲解见 docs/notes/research-ops.md。
"""

import base64
import fcntl
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
ROOT = REPO / "target" / "candidates"
TIMEOUT_S = 300
SANDBOX = ["sudo", "-n", "/usr/local/sbin/quant-build"]
SANDBOX_TIMEOUT_S = TIMEOUT_S + 60  # 单元自己 330 秒就会被停掉，这里只防 sudo 或 systemd 卡住
DETAIL_MAX = 4000

WORKSPACE = """\
[workspace]
resolver = "2"
members = ["strategy", "module"]

[profile.release]
panic = "abort"
opt-level = 3
lto = true
codegen-units = 1
"""
CRATE = """\
[package]
name = "{name}"
edition = "2021"
version = "0.0.0"
publish = false
{lib}
[dependencies]
quant-sdk = {{ path = "{sdk}" }}
{dep}"""


@dataclass(frozen=True)
class Result:
    wasm: bytes | None = None
    reject_kind: str | None = None  # compile | wasm_check
    detail: str | None = None


def fingerprint() -> str:
    """编译环境的指纹。这里面任何一个文件变了，同样的源码可能编出不同的模块，或者从拒绝变成通过。"""
    files = [
        *sorted((REPO / "sdk").rglob("*.rs")),
        REPO / "sdk/Cargo.toml", REPO / "strategies/template/src/lib.rs", REPO / "Cargo.lock",
        REPO / "rust-toolchain.toml", REPO / "scripts/check_wasm.py",
        Path(__file__), Path(__file__).with_name("srccheck.py"),
    ]  # fmt: skip
    h = hashlib.sha256()
    for f in files:
        h.update(f"{f.relative_to(REPO)}\0{hashlib.sha256(f.read_bytes()).hexdigest()}\n".encode())
    return h.hexdigest()


def _write_workspace(work: Path, source: str) -> None:
    sdk = (REPO / "sdk").as_posix()
    for sub in ("strategy/src", "module/src"):
        (work / sub).mkdir(parents=True, exist_ok=True)
    (work / "Cargo.toml").write_text(WORKSPACE)
    for name in ("Cargo.lock", "rust-toolchain.toml"):
        shutil.copy(REPO / name, work / name)
    (work / "strategy/Cargo.toml").write_text(
        CRATE.format(name="strategy", lib="", sdk=sdk, dep="")
    )
    (work / "strategy/src/lib.rs").write_text(source)
    (work / "module/Cargo.toml").write_text(
        CRATE.format(
            name="strategy-module",
            lib='\n[lib]\ncrate-type = ["cdylib"]\n',
            sdk=sdk,
            dep='strategy = { path = "../strategy" }\n',
        )
    )
    shutil.copy(REPO / "strategies/template/src/lib.rs", work / "module/src/lib.rs")


def _compile(source: str, root: Path) -> Result:
    """在 root 下面编译。只管编出字节，模块合不合格由 build 检查。"""
    work = root / "work"
    root.mkdir(parents=True, exist_ok=True)
    home = Path.home()
    cargo_home = Path(os.environ.get("CARGO_HOME", home / ".cargo"))
    rustup_home = Path(os.environ.get("RUSTUP_HOME", home / ".rustup"))
    # 只给编译需要的环境变量，数据库连接串之类的不往下传。
    env = {
        "PATH": os.environ["PATH"],
        "HOME": str(home),
        "CARGO_HOME": str(cargo_home),
        "RUSTUP_HOME": str(rustup_home),
        "CARGO_TARGET_DIR": str(root / "target"),
        "RUSTFLAGS": f"--remap-path-prefix={work}=. --remap-path-prefix={REPO}=repo "
        f"--remap-path-prefix={cargo_home}=cargo --remap-path-prefix={rustup_home}=rustup",
    }
    # ponytail: 全局锁，一次只编一个。隔离编译每次都是全新的 /tmp，不受这把锁限制。
    with open(root / "lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        _write_workspace(work, source)
        cmd = ["cargo", "build", "-q", "--release", "--offline", "--color", "never",
               "--target", "wasm32-unknown-unknown", "-p", "strategy-module"]  # fmt: skip
        try:
            proc = subprocess.run(cmd, cwd=work, env=env, capture_output=True, text=True, timeout=TIMEOUT_S)  # fmt: skip
        except subprocess.TimeoutExpired:
            return Result(reject_kind="compile", detail=f"编译超过 {TIMEOUT_S} 秒")
        if proc.returncode != 0:
            # 外壳 strategy-module 是固定的，它编不过也是源码的问题：没导出 Entry，或者链接时内存超限。
            if "could not compile `strategy" in proc.stderr:
                return Result(reject_kind="compile", detail=proc.stderr[:DETAIL_MAX])
            raise RuntimeError(f"编译环境有问题：\n{proc.stderr[-2000:]}")
        wasm = (root / "target/wasm32-unknown-unknown/release/strategy_module.wasm").read_bytes()
    if any(str(p).encode() in wasm for p in (home, root)):
        raise RuntimeError("模块里带着本机路径，路径改写没生效")
    return Result(wasm=wasm)


def _compile_in_sandbox(source: str) -> Result:
    try:
        proc = subprocess.run(SANDBOX, input=source.encode(), capture_output=True, timeout=SANDBOX_TIMEOUT_S)  # fmt: skip
    except subprocess.TimeoutExpired as e:
        raise RuntimeError(f"隔离编译 {SANDBOX_TIMEOUT_S} 秒没有返回") from e
    if proc.returncode != 0:
        raise RuntimeError(f"隔离编译没跑起来，退出码 {proc.returncode}：\n{proc.stderr.decode(errors='replace')[-2000:]}")  # fmt: skip
    out = json.loads(proc.stdout)
    if out["fingerprint"] != fingerprint():
        raise RuntimeError("隔离区里的代码和这边不是同一个版本，重新部署一次")
    wasm = base64.b64decode(out["wasm"], validate=True) if out["wasm"] is not None else None
    return Result(wasm, out["reject_kind"], out["detail"])


def build(source: str) -> Result:
    """源码的问题（编译不过、模块不合格）返回带 reject_kind 的结果；环境的问题抛异常。"""
    res = _compile_in_sandbox(source) if os.environ.get("QUANT_BUILD_SANDBOX") else _compile(source, ROOT)  # fmt: skip
    if res.wasm is None:
        return res
    # 模块检查留在隔离区外面做：里面那个进程万一被攻破，也不能替自己说「合格」。
    check = subprocess.run([sys.executable, REPO / "scripts/check_wasm.py", "/dev/stdin"], input=res.wasm, capture_output=True)  # fmt: skip
    if check.returncode != 0:
        return Result(reject_kind="wasm_check", detail=(check.stdout + check.stderr).decode()[:DETAIL_MAX])  # fmt: skip
    return res


def main() -> None:
    """隔离区里的入口，由 deploy/research/quant-build 拉起。每次都是空的 /tmp，编完整个丢掉。"""
    res = _compile(sys.stdin.buffer.read().decode(), Path(tempfile.gettempdir(), "quant-build"))
    wasm = base64.b64encode(res.wasm).decode() if res.wasm is not None else None
    print(json.dumps({"fingerprint": fingerprint(), "wasm": wasm, "reject_kind": res.reject_kind, "detail": res.detail}))  # fmt: skip


if __name__ == "__main__":
    main()
