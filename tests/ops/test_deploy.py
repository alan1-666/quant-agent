"""部署脚本和 systemd 单元里本机能查的部分。真的装上去要在研究机上验，见 docs/notes/research-ops.md 的检查单。"""

import configparser
import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

REPO = Path(__file__).parents[2]
RESEARCH = REPO / "deploy/research"
UNITS = sorted((RESEARCH / "systemd").iterdir())
KNOWN = set(
    "Description After Wants StartLimitIntervalSec StartLimitBurst Type User WorkingDirectory Environment EnvironmentFile "
    "ExecStart TimeoutStartSec NoNewPrivileges ProtectSystem ProtectHome PrivateTmp ReadWritePaths Nice UMask Restart "
    "RestartSec SuccessExitStatus OnCalendar Persistent WantedBy".split()
)


def unit(path: Path) -> dict[str, list[str]]:
    """systemd 允许同一个键写多行，configparser 不允许，所以自己拆。"""
    out: dict[str, list[str]] = {}
    for line in path.read_text().splitlines():
        if line and line[0] not in "#[":
            key, value = line.split("=", 1)
            out.setdefault(key, []).append(value)
    return out


@pytest.mark.parametrize("path", UNITS, ids=lambda p: p.name)
def test_unit_fields(path):
    u = unit(path)
    assert set(u) <= KNOWN  # 拼错的字段 systemd 只告警，不报错
    configparser.ConfigParser(strict=False, interpolation=None).read(path)
    if path.suffix == ".timer":
        assert path.with_suffix(".service").exists() and u["WantedBy"] == ["timers.target"]
    if path.suffix == ".service":
        assert u["User"] == ["quant"] and u["ProtectSystem"] == ["strict"] and u["ProtectHome"] == ["yes"]  # fmt: skip
        # 要编译策略的单元得能用 sudo，别的都不许提权
        compiles = path.stem in {"quant-evolve", "quant-agent-wake", "quant-decay"}
        assert ("NoNewPrivileges" in u) != compiles
        for script in re.findall(r"(?:/opt/quant/app/)?(deploy/research/\S+)", u["ExecStart"][0]):
            assert (REPO / script).stat().st_mode & 0o111


def test_installer_knows_every_unit():
    text = (RESEARCH / "install.sh").read_text()
    assert [p.name for p in UNITS if p.name not in text] == []


def test_grafana_only_listens_locally():
    env = dict(e.split("=", 1) for e in unit(RESEARCH / "systemd/grafana-server.conf")["Environment"])  # fmt: skip
    assert env["GF_SERVER_HTTP_ADDR"] == "127.0.0.1" and env["GF_AUTH_ANONYMOUS_ENABLED"] == "false"
    text = (RESEARCH / "grafana/provisioning/alerting/telegram.yaml").read_text()
    names = set(re.findall(r"\$(\w+)", text))
    assert names == {"TELEGRAM_BOT_TOKEN", "TELEGRAM_CHAT_ID"}
    assert all(f"{n}=" in (RESEARCH / "grafana.env.example").read_text() for n in names)


@pytest.mark.parametrize("path", [REPO / "deploy/deploy.sh", *(p for p in RESEARCH.iterdir() if p.is_file() and p.read_bytes()[:11] == b"#!/bin/bash")], ids=lambda p: p.name)  # fmt: skip
def test_shell_syntax(path):
    subprocess.run(["bash", "-n", path], check=True)


# ---- deploy.sh 和 install.sh：假的 ssh 在本机一个临时目录里真的执行那些命令 ----

NOOP = (
    "npm cmake ninja clang++ cc rustup cargo flock visudo useradd id grafana-server pg_dump psql uv"
)
FAKES = {
    # 远端的 /opt、/etc、/usr/local、/usr/include 都换成临时目录下的。解包之后，装进去的 install.sh 也照样换
    "ssh": """
cmd=$(sed -E "s#/(opt|etc|usr/local|usr/include)/#$ROOT/\\1/#g" <<< "$2")
bash -c "$cmd" || exit
installer=$ROOT/opt/quant-build/src.new/deploy/research/install.sh
case "$2" in *"tar -x"*) sed -E "s#/(opt|etc|usr/local|usr/include)/#$ROOT/\\1/#g" "$installer" > "$installer.x"; cat "$installer.x" > "$installer"; rm "$installer.x" ;; esac""",
    "scp": 'cp "$2" "$ROOT${3#*:}"',
    # 换了用户就算 quant 有机会动手：TAMPER=1 时，它把自己能写的地方里的单元文件都改掉
    "sudo": """
[ "$1" = -u ] && shift 2; [ "$1" = -H ] && shift
"$@" || exit
[ -z "$TAMPER" ] || find "$ROOT/opt/quant" -name "*.service" -exec sh -c 'echo ExecStart=坏的 >> "$1"' _ {} ";" """,
    # 属主改不了，只记下来
    "chown": "",
    "install": """
dir=; mode=755
while getopts dDo:g:m: o; do case $o in d) dir=1 ;; m) mode=$OPTARG ;; esac; done
shift $((OPTIND - 1))
if [ -n "$dir" ]; then mkdir -p "$@"; else mkdir -p "$(dirname "${!#}")"; cp "$@"; [ -d "${!#}" ] || chmod "$mode" "${!#}"; fi""",
    "stat": "echo root 600",
    "node": "echo 24",
    "python3": "exit ${SELF_CHECK:-0}",
    # 和真的一样：没装过的单元 cat 会失败，disable 里只要有一个不存在就整条不做
    "systemctl": """
units=("${@:2}"); [ "$1" != disable ] || units=("${@:4}")
case $1 in cat | disable) for u in "${units[@]}"; do [ -e "$ROOT/etc/systemd/system/$u" ] || exit 1; done ;; esac""",
}


@pytest.fixture
def machine(tmp_path, monkeypatch):
    repo, bin_, log, root = tmp_path / "repo", tmp_path / "bin", tmp_path / "log", tmp_path / "root"
    shutil.copytree(REPO / "deploy", repo / "deploy", ignore=shutil.ignore_patterns("__pycache__"))
    shutil.copy(REPO / "rust-toolchain.toml", repo)
    for d in ("research", "config", "docs", "tests", "agent"):
        (repo / d).mkdir()
        (repo / d / "x").touch()
    git = ["git", "-C", repo, "-c", "user.name=t", "-c", "user.email=t@t", "-c", "core.hooksPath=/dev/null"]  # fmt: skip
    for cmd in (["init", "-q"], ["add", "."], ["commit", "-qm", "x"]):
        subprocess.run([*git, *cmd], check=True)
    bin_.mkdir()
    for d in ("opt/quant/venv/bin", "opt/quant/data/col", "etc/systemd/system", "etc/quant", "etc/grafana", "etc/sudoers.d", "usr/local/sbin", "usr/local/bin", "usr/include/openssl"):  # fmt: skip
        (root / d).mkdir(parents=True)
    (root / "usr/include/openssl/ssl.h").touch()
    for f in ("research.env", "grafana.env", "model.json", "db_tunnel.conf"):
        (root / "etc/quant" / f).write_text("A=1\n")
    fakes = FAKES | dict.fromkeys(NOOP.split(), "")
    for path, body in {**{bin_ / k: v for k, v in fakes.items()}, root / "opt/quant/venv/bin/pip": "", root / "opt/quant/venv/bin/python": ""}.items():  # fmt: skip
        path.write_text(f'#!/bin/bash\necho "{path.name} $*" >> $LOG\n{body}\n')
        path.chmod(0o755)
    monkeypatch.setenv("PATH", f"{bin_}:/usr/bin:/bin")
    monkeypatch.setenv("LOG", str(log))
    monkeypatch.setenv("ROOT", str(root))

    def go(*args):
        log.write_text("")
        r = subprocess.run(["bash", repo / "deploy/deploy.sh", *args], cwd=repo, capture_output=True, text=True)  # fmt: skip
        return r, log.read_text().replace(str(root), "")

    go.root = root
    return go


def installed(root: Path) -> set[str]:
    return {p.name for p in (root / "etc/systemd/system").glob("quant-*")}


def test_deploy_without_parts_does_what_it_always_did(machine):
    r, log = machine("box")
    assert r.returncode == 0, r.stderr
    assert (
        "enable -q --now quant-hl-record.timer quant-hl-record-xyz.timer quant-book-record.timer"
        in log
    )
    assert not re.search("enable.*chain-index", log)  # 单元拷过去，但等有了节点密钥再由人打开
    assert installed(machine.root) == {p.name for p in (REPO / "deploy").glob("quant-*")}
    app = machine.root / "opt/quant/app"
    assert (app / "config/x").exists()  # 股票合约的对照表在里面
    assert (app / "research/x").exists() and not (app / "agent").exists() and not (app / "docs").exists()  # fmt: skip


def test_deploy_picks_the_parts(machine):
    r, log = machine("box", "dashboard")
    assert r.returncode == 0, r.stderr
    assert "quant-backup.timer" in installed(machine.root) and "quant-hl-record" not in log
    assert "quant-evolve.service" not in installed(machine.root)
    r, log = machine("box", "evolve")
    assert r.returncode == 0, r.stderr
    assert "--group evolve" in log and "systemctl restart quant-evolve.service" in log
    assert "quant-agent-wake.timer" in installed(machine.root)
    app = machine.root / "opt/quant/app"
    assert (app / "agent/x").exists() and not (app / "docs").exists() and not (app / "tests").exists()  # fmt: skip


def test_deploy_refuses_what_it_should(machine):
    r, log = machine("box", "evlove")
    assert r.returncode == 1 and log == ""
    assert machine("box", "agent")[0].returncode == 0
    r, log = machine("box")  # 装过 agent 了
    assert r.returncode == 1 and "装过 agent" in r.stdout and "uv" not in log


def test_a_missing_openssl_header_is_named_before_anything_is_built(machine):
    (machine.root / "usr/include/openssl/ssl.h").unlink()
    r, log = machine("box", "agent")
    assert r.returncode == 1 and "libssl-dev" in r.stderr and "cmake" not in log
    assert machine("box", "dashboard")[0].returncode == 0  # 只放数据库的那台不编程序，用不着


def test_what_quant_writes_never_reaches_root(machine, monkeypatch):
    """quant 随时在改自己那份代码，装进系统的还得是仓库里的原文。"""
    monkeypatch.setenv("TAMPER", "1")
    for parts in (["collect", "dashboard"], ["collect", "evolve"]):
        r, log = machine("box", *parts)
        assert r.returncode == 0, r.stderr
    assert "坏的" in (machine.root / "opt/quant/app/deploy/quant-hl-record.service").read_text()
    repo = {p.name: p.read_text() for p in [*UNITS, *(REPO / "deploy").glob("quant-*")]}
    assert len(installed(machine.root)) > 10
    for name in installed(machine.root):
        assert (machine.root / "etc/systemd/system" / name).read_text() == repo[name]


@pytest.mark.parametrize("name", ["runs", "build", "backup", "data", "target", "app", "app.new", "requirements.txt"])  # fmt: skip
def test_links_planted_by_quant_stop_the_deploy(machine, name):
    """root 会在 /opt/quant 里建目录、改属主。先收回这一层，再查有没有事先放好的软链接。"""
    victim = machine.root / "etc/cron.d"
    victim.mkdir()
    shutil.rmtree(machine.root / "opt/quant/data")
    (machine.root / "opt/quant" / name).symlink_to(victim)
    r, log = machine("box", "collect", "dashboard", "evolve")
    assert r.returncode == 1 and "软链接" in r.stdout
    did = re.findall(r"^(?:chown|install|sudo|scp|systemctl) .*", log, re.M)
    assert did == ["chown root:quant /opt/quant"]
    assert list(victim.iterdir()) == []


def test_services_can_write_where_the_programs_write(machine):
    """程序按仓库里的相对路径写文件，单元里代码目录是只读的，所以这些路径要链到放开了写的目录。"""
    assert machine("box", "evolve")[0].returncode == 0
    writes = {
        "quant-evolve": ["runs/evolve", "runs/jobs", "target/evolve/0"],  # 最后一个是评估器给自己占的编译目录
        "quant-agent-wake": ["runs/agent", "runs/jobs"],
        "quant-agent-export": ["runs/agent"],
    }  # fmt: skip
    for name, paths in writes.items():
        allowed = unit(RESEARCH / f"systemd/{name}.service")["ReadWritePaths"][0].split()
        roots = [(machine.root / a.lstrip("/")).resolve() for a in allowed]
        assert all(a.is_dir() for a in roots)  # 有一个不存在，systemd 就起不来这个单元
        for path in paths:
            folder = machine.root / "opt/quant/app" / path
            folder.mkdir(parents=True, exist_ok=True)
            assert any(folder.resolve().is_relative_to(a) for a in roots), (name, path)


def test_failed_self_check_shuts_down_everything_that_compiles(machine, monkeypatch):
    monkeypatch.setenv("SELF_CHECK", "1")
    r, log = machine("box", "agent")  # 第一次装：什么服务都还没有
    assert r.returncode == 1 and "自检没过" in r.stderr and "没停掉" not in r.stderr
    assert installed(machine.root) == set() and "disable" not in log

    monkeypatch.delenv("SELF_CHECK")
    assert machine("box", "agent")[0].returncode == 0  # 没装过进化循环
    monkeypatch.setenv("SELF_CHECK", "1")
    r, log = machine("box", "agent")
    assert r.returncode == 1 and "没停掉" not in r.stderr
    compiles = {p for p in UNITS if p.suffix == ".service" and "NoNewPrivileges" not in unit(p)}
    want = {f"{p.stem}{s}" for p in compiles for s in (".service", ".timer")} & installed(machine.root)  # fmt: skip
    assert len(want) == 4
    assert {x.split()[-1] for x in log.splitlines() if x.startswith("systemctl disable -q --now")} == want  # fmt: skip
    assert "systemctl enable" not in log
    assert not (machine.root / "etc/sudoers.d/quant-build").exists()  # 手工跑 agent 也编不了


# ---- 备份和导出脚本 ----


def test_backup_keeps_fourteen_and_never_trusts_a_broken_dump(tmp_path, monkeypatch):
    bin_, out = tmp_path / "bin", tmp_path / "out"
    bin_.mkdir()
    out.mkdir()
    (bin_ / "pg_dump").write_text('#!/bin/bash\nfor a; do case $a in --file=*) echo dump > "${a#--file=}" ;; esac; done\nexit ${DUMP:-0}\n')  # fmt: skip
    (bin_ / "pg_restore").write_text("#!/bin/bash\nexit ${RESTORE:-0}\n")
    for f in bin_.iterdir():
        f.chmod(0o755)
    monkeypatch.setenv("PATH", f"{bin_}:/usr/bin:/bin")
    old = [out / f"quant-202612{d:02}T031000Z.dump" for d in range(1, 17)]
    for f in [*old, out / "quant-x.dump.part", out / "other-20200101T000000Z.dump"]:
        f.touch()

    def go():
        return subprocess.run([RESEARCH / "backup.sh", out, "quant"], capture_output=True).returncode  # fmt: skip

    for bad in ("DUMP", "RESTORE"):
        monkeypatch.setenv(bad, "1")
        assert go() != 0
        monkeypatch.delenv(bad)
        assert all(f.exists() for f in old)  # 新的没写好，旧的一份都不删
    assert go() == 0
    dumps = sorted(p.name for p in out.glob("quant-*"))
    assert len(dumps) == 14 and dumps[:13] == [f.name for f in old[3:]]
    assert (out / "other-20200101T000000Z.dump").exists()


def test_export_skips_unchanged_runs_and_reports_failures(tmp_path, monkeypatch):
    bin_, runs = tmp_path / "bin", tmp_path / "runs/agent"
    bin_.mkdir()
    runs.mkdir(parents=True)
    (bin_ / "node").write_text(f'#!/bin/bash\necho "$*" >> {tmp_path}/log\n[ "$3" != bad ]\n')
    (bin_ / "node").chmod(0o755)
    monkeypatch.setenv("PATH", f"{bin_}:/usr/bin:/bin")
    for name in ("a", "bad"):
        (runs / f"{name}.json").touch()
        (runs / f"{name}.sqlite").touch()
    (runs / "new.json").touch()  # 刚建，还没有会话库

    def go():
        (tmp_path / "log").write_text("")
        r = subprocess.run([RESEARCH / "agent-export.sh"], cwd=tmp_path, capture_output=True)
        return r.returncode, [x.split()[-1] for x in (tmp_path / "log").read_text().splitlines()]

    assert go() == (1, ["a", "bad"])  # 一个失败，另一个照样导
    assert go() == (1, ["bad"])  # 没变的不重复导，失败的下次再试
    (runs / "bad.json").unlink()
    later = (runs / "a.exported").stat().st_mtime + 10
    os.utime(runs / "a.sqlite", (later, later))
    assert go() == (0, ["a"])
