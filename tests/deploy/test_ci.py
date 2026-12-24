"""流水线、依赖和本机的 check.sh：来源要钉死，少装东西要说得清，顺序不能反。"""

import os
import re
import subprocess
from pathlib import Path

import pytest

REPO = Path(__file__).parents[2]
WORKFLOWS = {p.stem: p.read_text() for p in (REPO / ".github/workflows").glob("*.yml")}
CMAKE = (REPO / "CMakeLists.txt").read_text()


def test_actions_are_pinned_to_a_commit():
    """标签能被改指别处。交易机直接用 cpp 编的程序，那次运行里只许有 GitHub 自己的 action。"""
    for name, text in WORKFLOWS.items():
        for action in re.findall(r"uses: (.+)", text):
            assert re.fullmatch(r"[\w/-]+@[0-9a-f]{40} # v\d+\.\d+\.\d+", action), (name, action)
            assert name != "cpp" or action.startswith("actions/"), action
    assert "\n  workflow_dispatch:" in WORKFLOWS["cpp"]  # 产物过期了，靠它重编一份


def test_a_broken_build_lists_every_error():
    """平时在 Mac 上写，有的错只有在 Linux 上才编得出来。默认遇到第一个就停，那就只能修一个推一次。"""
    for name in ("cpp", "engine"):
        assert re.search(r"cmake --build \S.* -- -k 0\b", WORKFLOWS[name]), name


def test_dependencies_are_pinned():
    declared = re.findall(r"FetchContent_Declare\((\w+)([^)]*)\)", CMAKE)
    assert len(declared) == CMAKE.count("FetchContent_Declare(") >= 8
    for name, body in declared:
        assert re.search(r"URL_HASH SHA256=([0-9a-f]{64}|\$\{_wt_sha\})\s", body + "\n") or re.search(r"GIT_TAG [0-9a-f]{40}\s", body + "\n"), name  # fmt: skip


def test_every_module_is_built():
    """写死每个目录。以前是「有就编」，目录改名或者漏提交，那个模块和它的测试就悄悄不编了。"""
    built = set(re.findall(r"^\s*add_subdirectory\((\S+)\)", CMAKE, re.M))
    assert "if(EXISTS" not in CMAKE.split("enable_testing()")[1]
    here = {str(p.parent.relative_to(REPO)) for d in ("libs/*", "apps/*", "bench", "fuzz") for p in REPO.glob(f"{d}/CMakeLists.txt")}  # fmt: skip
    assert built == here


# ---- check.sh：全换成假命令，只记下按什么顺序跑了什么 ----

TOOLS = "uv cmake ctest ninja cargo npm git uname scripts/build_strategy.sh"


@pytest.fixture
def check(tmp_path):
    for d in ("scripts", "agent", "opt/openssl@3"):
        (tmp_path / d).mkdir(parents=True)
    (tmp_path / "check.sh").write_text((REPO / "check.sh").read_text().replace("/opt/homebrew", "$BREW"))  # fmt: skip
    # 有用的那句都不放在最后一行，和真的一样：只留最后一行的写法，要能看出来丢了东西
    bodies = dict.fromkeys(TOOLS.split(), "") | {
        "node": "echo $NODE",
        "uname": "echo $UNAME",
        "ctest": 'echo "1 - x_test (Failed)"; echo "100% tests passed"',
        "uv": """case "$*" in *pytest*-rs*) echo "SKIPPED [3] 没有行情" ;; esac
case "$*" in *pytest*) echo "5 passed, 3 skipped" ;; esac""",
        "npm": '[ "$1" != test ] || echo "ℹ pass 1"',
        "cargo": '[ "$1" != test ] || echo "test result: ok"',
    }
    for name, body in bodies.items():
        path = tmp_path / name
        path.write_text(f'#!/bin/bash\necho "{name} $*" >> {tmp_path}/log\n{body}\n[[ -z "$FAIL" || "{name} $*" != $FAIL* ]] || {{ echo 坏在这里; echo 失败了; exit 1; }}\n')  # fmt: skip
        path.chmod(0o755)

    def run(*args, **env) -> tuple[subprocess.CompletedProcess, str]:
        (tmp_path / "log").write_text("")
        env = {"PATH": f"{tmp_path}:/usr/bin:/bin", "QUANT_DATABASE_URL": "x", "HOME": os.environ["HOME"], "NODE": "24", "UNAME": "Linux", "BREW": "/没有"} | env  # fmt: skip
        r = subprocess.run(["bash", tmp_path / "check.sh", *args], env=env, capture_output=True, text=True)  # fmt: skip
        return r, (tmp_path / "log").read_text()

    return run


def test_check_says_what_is_missing_before_doing_anything(check, tmp_path):
    def refused(why, **env):
        r, log = check(**env)
        assert r.returncode == 1 and why in r.stderr and len(r.stderr.splitlines()) == 1
        assert "cmake" not in log and "npm" not in log and "uv" not in log

    refused("QUANT_DATABASE_URL", QUANT_DATABASE_URL="")
    refused("Node 24", NODE="22")
    refused("OpenSSL 3", UNAME="Darwin")
    (tmp_path / "uv").unlink()
    refused("没有装 uv")


def test_check_builds_before_it_tests(check, tmp_path):
    r, log = check()
    assert r.returncode == 0, r.stderr
    order = ["cargo fetch", "cmake --build --preset release", "scripts/build_strategy.sh", "uv run --group evolve pytest", "cmake --build --preset asan", "cmake --build --preset tsan"]  # fmt: skip
    assert sorted(order, key=log.index) == order
    assert "SKIPPED [3] 没有行情" in r.stdout and "全部通过" in r.stdout
    r, log = check("quick", UNAME="Darwin", BREW=str(tmp_path))
    assert r.returncode == 0 and "asan" not in log and "pytest" in log


@pytest.mark.parametrize("what", ["cmake --build --preset release", "ctest --preset release", "ctest --preset asan", "npm test", "cargo test", "uv run --group evolve pytest"])  # fmt: skip
def test_check_shows_why_it_failed(check, what):
    r, _ = check(FAIL=what)
    assert r.returncode != 0 and "坏在这里" in r.stdout + r.stderr and "全部通过" not in r.stdout
