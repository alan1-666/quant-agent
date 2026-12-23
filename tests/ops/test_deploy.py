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


# ---- deploy.sh：假的 ssh、scp、uv，在一个临时仓库里跑 ----


@pytest.fixture
def deploy(tmp_path, monkeypatch):
    repo, bin_, log = tmp_path / "repo", tmp_path / "bin", tmp_path / "log"
    (repo / "deploy").mkdir(parents=True)
    shutil.copy(REPO / "deploy/deploy.sh", repo / "deploy/deploy.sh")
    for d in ("research", "docs", "tests", "agent"):
        (repo / d).mkdir()
        (repo / d / "x").touch()
    git = ["git", "-C", repo, "-c", "user.name=t", "-c", "user.email=t@t", "-c", "core.hooksPath=/dev/null"]  # fmt: skip
    for cmd in (["init", "-q"], ["add", "."], ["commit", "-qm", "x"]):
        subprocess.run([*git, *cmd], check=True)
    bin_.mkdir()
    for name, body in {
        "ssh": 'echo "ssh $*" >> $LOG\ncase "$2" in *"tar -x"*) tar -t | sed "s/^/file /" >> $LOG ;; *"test ! -e"*) exit ${HAS_AGENT:-0} ;; esac',
        "scp": 'echo "scp $*" >> $LOG',
        "uv": 'echo "uv $*" >> $LOG',
    }.items():
        (bin_ / name).write_text(f"#!/bin/bash\n{body}\n")
        (bin_ / name).chmod(0o755)
    monkeypatch.setenv("PATH", f"{bin_}:/usr/bin:/bin")
    monkeypatch.setenv("LOG", str(log))

    def go(*args):
        log.write_text("")
        r = subprocess.run(["bash", repo / "deploy/deploy.sh", *args], cwd=repo, capture_output=True, text=True)  # fmt: skip
        return r, log.read_text()

    return go


def test_deploy_without_parts_does_what_it_always_did(deploy):
    r, log = deploy("box")
    assert r.returncode == 0, r.stderr
    assert "enable -q --now quant-hl-record.timer quant-chain-index.timer" in log
    assert "install.sh" not in log and "evolve" not in log
    assert "file research/x" in log and "file agent/x" not in log and "file docs/x" not in log


def test_deploy_picks_the_parts(deploy):
    r, log = deploy("box", "dashboard")
    assert r.returncode == 0 and "install.sh dashboard" in log and "quant-hl-record" not in log
    r, log = deploy("box", "evolve")
    assert r.returncode == 0 and "install.sh agent evolve" in log and "--group evolve" in log
    assert "file agent/x" in log and "file docs/x" not in log and "file tests/x" not in log


def test_deploy_refuses_what_it_should(deploy, monkeypatch):
    r, log = deploy("box", "evlove")
    assert r.returncode == 1 and log == ""
    monkeypatch.setenv("HAS_AGENT", "1")
    r, log = deploy("box")
    assert r.returncode == 1 and "装过 agent" in r.stdout and "tar" not in log
    assert deploy("box", "agent")[0].returncode == 0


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
