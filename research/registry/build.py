"""把一份策略源码编成 wasm 模块。

源码放进一个固定的工作区（策略 crate + 固定的外壳 crate），离线编译，再做模块检查。
工作区路径固定，所以同一台机器上同样的源码得到同样的字节。
研究机上 cargo 还要换成没有权限的系统用户来跑（A1.1），这里不管。
"""

import fcntl
import hashlib
import os
import shutil
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
ROOT = REPO / "target" / "candidates"
TIMEOUT_S = 300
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


def build(source: str) -> Result:
    """源码的问题（编译不过、模块不合格）返回带 reject_kind 的结果；环境的问题抛异常。"""
    work = ROOT / "work"
    ROOT.mkdir(parents=True, exist_ok=True)
    home = Path.home()
    cargo_home = Path(os.environ.get("CARGO_HOME", home / ".cargo"))
    rustup_home = Path(os.environ.get("RUSTUP_HOME", home / ".rustup"))
    # 只给编译需要的环境变量，数据库连接串之类的不往下传。
    env = {
        "PATH": os.environ["PATH"],
        "HOME": str(home),
        "CARGO_HOME": str(cargo_home),
        "RUSTUP_HOME": str(rustup_home),
        "CARGO_TARGET_DIR": str(ROOT / "target"),
        "RUSTFLAGS": f"--remap-path-prefix={work}=. --remap-path-prefix={REPO}=repo "
        f"--remap-path-prefix={cargo_home}=cargo --remap-path-prefix={rustup_home}=rustup",
    }
    # ponytail: 全局锁，一次只编一个；P1 的循环要并行时改成每个 worker 一个工作区。
    with open(ROOT / "lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        _write_workspace(work, source)
        cmd = ["cargo", "build", "-q", "--release", "--offline", "--color", "never",
               "--target", "wasm32-unknown-unknown", "-p", "strategy-module"]  # fmt: skip
        try:
            proc = subprocess.run(cmd, cwd=work, env=env, capture_output=True, text=True, timeout=TIMEOUT_S)  # fmt: skip
        except subprocess.TimeoutExpired:
            return Result(reject_kind="compile", detail=f"编译超过 {TIMEOUT_S} 秒")
        if proc.returncode != 0:
            if "could not compile `strategy`" in proc.stderr:
                return Result(reject_kind="compile", detail=proc.stderr[:DETAIL_MAX])
            raise RuntimeError(f"编译环境有问题：\n{proc.stderr[-2000:]}")
        out = ROOT / "target/wasm32-unknown-unknown/release/strategy_module.wasm"
        wasm = out.read_bytes()
        check = subprocess.run([sys.executable, REPO / "scripts/check_wasm.py", out], capture_output=True, text=True)  # fmt: skip
    if check.returncode != 0:
        return Result(reject_kind="wasm_check", detail=(check.stdout + check.stderr)[:DETAIL_MAX])
    if str(home).encode() in wasm:
        raise RuntimeError("模块里带着本机路径，路径改写没生效")
    return Result(wasm=wasm)
