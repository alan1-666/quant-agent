"""编译隔离：假的 sudo 和 systemd-run 核对命令行，剩下的（python、cargo）是真的。
真机上拦不拦得住由 deploy/research/sandbox_check.py 证明，这里证明不了。
"""

import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

from deploy.research import sandbox_check
from research.registry import build

REPO = Path(__file__).parents[2]
WRAPPER = REPO / "deploy/research/quant-build"
SEED = (REPO / "strategies/seed/src/lib.rs").read_text()


def script(path: Path, body: str) -> Path:
    path.write_text(body)
    path.chmod(0o755)
    return path


@pytest.fixture
def fake(tmp_path, monkeypatch):
    """PATH 上放一个假 sudo，它转去跑真的包装脚本；脚本里的 systemd-run 换成假的，把参数记下来再执行 -- 后面的命令。"""
    log = tmp_path / "argv.json"
    (tmp_path / "tmp").mkdir()
    fake_run = script(
        tmp_path / "systemd-run",
        f"#!{sys.executable}\n"
        "import json, os, sys\n"
        "argv = sys.argv[1:]\n"
        f"json.dump(argv, open({str(log)!r}, 'w'))\n"
        f"if os.path.exists({str(tmp_path / 'reply')!r}): exec(open({str(tmp_path / 'reply')!r}).read())\n"
        "cmd = argv[argv.index('--') + 1:]\n"
        "env = dict(a.removeprefix('--setenv=').split('=', 1) for a in argv if a.startswith('--setenv='))\n"
        f"env |= {{'TMPDIR': {str(tmp_path / 'tmp')!r}, 'PATH': {os.environ['PATH']!r}, 'CARGO_HOME': {os.environ.get('CARGO_HOME', str(Path.home() / '.cargo'))!r}, 'RUSTUP_HOME': {os.environ.get('RUSTUP_HOME', str(Path.home() / '.rustup'))!r}}}\n"
        f"cmd = [{sys.executable!r}, *(c.replace('/opt/quant-build/src', {str(REPO)!r}) for c in cmd[1:])]\n"
        "os.execve(cmd[0], cmd, env)\n",
    )
    text = WRAPPER.read_text()
    assert text.count("/usr/bin/systemd-run") == 1
    wrapper = script(tmp_path / "quant-build", text.replace("/usr/bin/systemd-run", str(fake_run)))
    script(tmp_path / "sudo", f'#!/bin/bash\n[ "$*" = "-n /usr/local/sbin/quant-build" ] || {{ echo "sudo: 不许：$*" >&2; exit 1; }}\nexec {wrapper}\n')  # fmt: skip
    monkeypatch.setenv("PATH", f"{tmp_path}:{os.environ['PATH']}")
    monkeypatch.setenv("QUANT_BUILD_SANDBOX", "1")
    monkeypatch.setenv("QUANT_DATABASE_URL", "postgresql://secret")
    return log, tmp_path, wrapper


def props(argv: list[str]) -> dict[str, str]:
    return dict(argv[i + 1].split("=", 1) for i, a in enumerate(argv) if a == "-p")


def reply(tmp_path: Path, code: str) -> None:
    (tmp_path / "reply").write_text(code + "\nsys.exit(0)")


def test_the_command_line_carries_every_limit(fake):
    log, tmp_path, _ = fake
    reply(tmp_path, f"print(json.dumps({{'fingerprint': {build.fingerprint()!r}, 'wasm': None, 'reject_kind': 'compile', 'detail': '错'}}))")  # fmt: skip
    assert build.build("源码") == build.Result(reject_kind="compile", detail="错")
    argv = json.loads(log.read_text())
    p = props(argv)
    assert {k: p[k] for k in ("User", "InaccessiblePaths", "ProtectHome", "ProtectSystem", "PrivateNetwork", "RestrictAddressFamilies", "NoNewPrivileges", "CapabilityBoundingSet", "MemoryMax", "RuntimeMaxSec")} == {
        "User": "quant-build", "InaccessiblePaths": "/etc/quant /opt/quant /dev/shm", "ProtectHome": "yes", "ProtectSystem": "strict",
        "PrivateNetwork": "yes", "RestrictAddressFamilies": "", "NoNewPrivileges": "yes", "CapabilityBoundingSet": "",
        "MemoryMax": "2G", "RuntimeMaxSec": "330",
    }  # fmt: skip
    assert not {"ReadWritePaths", "BindPaths", "BindReadOnlyPaths", "EnvironmentFile"} & set(p)
    assert argv[argv.index("--") :] == ["--", "/usr/bin/python3", "-I", "/opt/quant-build/src/research/registry/build.py"]  # fmt: skip
    assert "源码" not in " ".join(argv) and "secret" not in " ".join(argv)
    assert int(p["RuntimeMaxSec"]) > build.TIMEOUT_S  # 先由里面报「编译超时」，不是整个被停掉
    assert build.SANDBOX_TIMEOUT_S > int(p["RuntimeMaxSec"])


@pytest.mark.skipif(shutil.which("cargo") is None, reason="需要 Rust 工具链")
def test_sandboxed_build_end_to_end(fake):
    good = build.build(SEED)
    assert good.reject_kind is None and good.wasm[:4] == b"\0asm"
    assert build.build(SEED).wasm == good.wasm
    bad = build.build(SEED.replace("let latest = closes[0];", "let latest: u8 = closes[0];"))
    assert bad.reject_kind == "compile" and "mismatched types" in bad.detail
    leak = build.build(SEED + '\npub const L: Option<&str> = option_env!("QUANT_DATABASE_URL");\nconst _: () = assert!(L.is_none());')  # fmt: skip
    assert leak.reject_kind is None  # 编译期断言成立：数据库连接串没有传进去


def test_wrapper_takes_no_arguments_except_the_self_check(fake):
    log, _, wrapper = fake
    for args in (["-p", "User=root"], ["--self-check", "x"], ["x"], [""]):
        r = subprocess.run([wrapper, *args], capture_output=True)
        assert r.returncode == 2 and not log.exists()
    subprocess.run([wrapper, "--self-check"], capture_output=True)
    argv = json.loads(log.read_text())
    assert argv[-3:] == ["-I", "/opt/quant-build/src/deploy/research/sandbox_check.py", "--inside"]
    subprocess.run([wrapper], input=b"", capture_output=True)
    # 自检和真正的编译用的是同一组限制，不然自检证明不了什么
    assert json.loads(log.read_text())[:-2] == argv[:-3]


def test_environment_failures_are_not_blamed_on_the_strategy(fake, monkeypatch):
    _, tmp_path, _ = fake
    reply(tmp_path, "print('systemd 坏了', file=sys.stderr); sys.exit(1)")
    with pytest.raises(RuntimeError, match="systemd 坏了"):
        build.build(SEED)
    reply(tmp_path, "print(json.dumps({'fingerprint': '旧', 'wasm': None, 'reject_kind': 'compile', 'detail': ''}))")  # fmt: skip
    with pytest.raises(RuntimeError, match="不是同一个版本"):
        build.build(SEED)
    monkeypatch.setattr(build, "SANDBOX", ["sudo", "-n", "/usr/bin/systemd-run"])
    with pytest.raises(RuntimeError, match="不许"):
        build.build(SEED)


def test_module_check_runs_outside_the_sandbox(fake):
    _, tmp_path, _ = fake
    reply(tmp_path, f"print(json.dumps({{'fingerprint': {build.fingerprint()!r}, 'wasm': 'AGFzbQEAAAA=', 'reject_kind': None, 'detail': None}}))")  # fmt: skip
    res = build.build("x")
    assert res.reject_kind == "wasm_check" and "缺导出" in res.detail


def test_sudoers_allows_exactly_this_command():
    text = (REPO / "deploy/research/quant-build.sudoers").read_text()
    rules = [x for x in text.splitlines() if x and not x.startswith("#")]
    assert rules[0] == f'Cmnd_Alias QUANT_BUILD = {build.SANDBOX[-1]} ""'  # "" = 不许带参数
    assert [r for r in rules if "NOPASSWD" in r] == ["quant ALL=(root) NOPASSWD: QUANT_BUILD"]
    assert build.SANDBOX[:-1] == ["sudo", "-n"]
    if shutil.which("visudo"):
        subprocess.run(["visudo", "-cf", REPO / "deploy/research/quant-build.sudoers"], check=True, capture_output=True)  # fmt: skip


def test_the_probe_only_accepts_a_real_refusal(tmp_path):
    """自检自己不能说瞎话：读得到、不存在，都不算拦住了。"""
    secret = tmp_path / "secret"
    secret.write_text("k")
    assert "没拦住" in sandbox_check.denied(lambda: sandbox_check.read(str(secret)))
    assert "别的错" in sandbox_check.denied(lambda: sandbox_check.read(str(tmp_path / "没有")))
    assert "没拦住" in sandbox_check.denied(lambda: sandbox_check.write(str(tmp_path)))
    if os.getuid() != 0:
        secret.chmod(0)
        assert sandbox_check.denied(lambda: sandbox_check.read(str(secret))) == ""


def test_the_probe_tries_every_shared_scratch_place():
    """Linux 上谁都能写的地方，除了每次都是新的 /tmp。漏掉一个，候选之间就能留东西，自检还会全部通过。"""
    assert {"/var/tmp", "/run/lock", "/dev/shm"} <= set(sandbox_check.READ_ONLY)


def test_hidden_paths_are_the_ones_the_units_use():
    """密钥文件挪了地方而自检没跟着改，就会去试一个不存在的路径。"""
    units = "".join(p.read_text() for p in (REPO / "deploy/research/systemd").glob("*.service"))
    assert set(re.findall(r"EnvironmentFile=(/etc/quant/\S+)", units)) == {sandbox_check.SECRET}
