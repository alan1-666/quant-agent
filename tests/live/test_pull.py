"""登记库 → 本地目录。"""

import json
import os
import threading

import pytest

from research.approval import keys
from research.live import pull
from research.registry import store
from tests.approval.test_stages import sign

NOW = 1_900_000_000_000_000_000


def signed(conn, cid, stage="LIVE_SMALL", capital=500 * 10**8):
    sign(conn, cid, stage, max_capital=capital, max_leverage_bp=10_000)


def manifest(root, sid=1):
    return json.loads((root / f"strategies.d/{sid}/manifest.json").read_text())


def run(conn, root, now=NOW):
    lines, errors = pull.pull(conn, root, now)
    assert errors == [], errors
    return lines


def test_paper_then_live_then_demoted_then_approved_again(conn, paper, tmp_path):
    cid = paper()
    assert run(conn, tmp_path) == ["策略 1：写好了，PAPER"]
    folder = tmp_path / "strategies.d/1"
    assert sorted(os.listdir(folder)) == ["manifest.json", "strategy.wasm"]
    assert (folder / "strategy.wasm").read_bytes() == store.wasm(conn, cid)
    m = manifest(tmp_path)
    assert (m["stage"], m["mode"], m["account_id"], m["capital"]) == ("PAPER", "paper", 101, 10_000 * 10**8)  # fmt: skip
    assert run(conn, tmp_path) == []  # 没有变化就不写

    signed(conn, cid)
    assert run(conn, tmp_path) == ["策略 1：写好了，LIVE_SMALL"]
    m = manifest(tmp_path)
    assert (m["stage"], m["mode"], m["account_id"], m["capital"]) == ("LIVE_SMALL", "live", 7, 500 * 10**8)  # fmt: skip
    assert json.loads((folder / "approval.json").read_text())["payload"] == store.deployments(conn)[0]["payload"]  # fmt: skip
    assert pull.last_demotion(tmp_path, 1) == 0

    store.set_stage(conn, cid, "PAPER", who="decay", why="")
    run(conn, tmp_path, NOW + 1)
    assert pull.last_demotion(tmp_path, 1) == NOW + 1  # 本机看到的时间，不是登记库说的
    assert manifest(tmp_path)["mode"] == "paper" and not (folder / "approval.json").exists()
    run(conn, tmp_path, NOW + 2)
    assert pull.last_demotion(tmp_path, 1) == NOW + 1

    signed(conn, cid)
    run(conn, tmp_path, NOW + 3)
    assert manifest(tmp_path)["mode"] == "live" and pull.last_demotion(tmp_path, 1) == NOW + 1


def test_a_demotion_missed_while_offline_is_recorded(conn, paper, tmp_path):
    """停机期间降级后又重新批准，本机前后看到的都是 LIVE_SMALL。"""
    cid = paper()
    signed(conn, cid)
    run(conn, tmp_path)
    store.set_stage(conn, cid, "PAPER", who="decay", why="")
    signed(conn, cid)
    at = store.deployments(conn)[0]["demoted_at"]
    run(conn, tmp_path)
    assert pull.last_demotion(tmp_path, 1) // 1000 == round(at.timestamp() * 10**6)
    run(conn, tmp_path)
    assert len(list((tmp_path / "demotions").iterdir())) == 1


def test_a_registry_clock_in_the_future_cannot_lock_us_out(conn, paper, tmp_path):
    cid = paper()
    signed(conn, cid)
    store.set_stage(conn, cid, "PAPER", who="decay", why="")
    conn.execute("update stage_change set created = '2200-01-01'")
    run(conn, tmp_path, NOW)
    assert pull.last_demotion(tmp_path, 1) == NOW


def test_an_unreadable_local_manifest_counts_as_live(conn, paper, tmp_path):
    paper()
    run(conn, tmp_path)
    (tmp_path / "strategies.d/1/manifest.json").write_text("{")
    run(conn, tmp_path, NOW + 5)
    assert pull.last_demotion(tmp_path, 1) == NOW + 5 and manifest(tmp_path)["stage"] == "PAPER"


def test_retired_strategies_are_removed_and_unknown_ones_are_left_alone(conn, paper, tmp_path):
    cid = paper()
    signed(conn, cid)
    run(conn, tmp_path)
    store.retire(conn, cid, who="子", why="")
    assert run(conn, tmp_path, NOW + 1) == ["策略 1：已下线，删掉本地目录"]
    assert os.listdir(tmp_path / "strategies.d") == [".tmp-1"] and pull.last_demotion(tmp_path, 1) == NOW + 1  # fmt: skip
    assert run(conn, tmp_path) == []

    (tmp_path / "strategies.d/99").mkdir()  # 连错了库也不能把正在跑的删掉
    _, errors = pull.pull(conn, tmp_path, NOW)
    assert errors == ["99：本地有、登记库里没有，没有动它"] and (tmp_path / "strategies.d/99").exists()  # fmt: skip


def test_one_bad_strategy_does_not_stop_the_others(conn, paper, tmp_path):
    paper("a", 101), paper("b", 102)
    conn.execute("update candidate set wasm = 'evil' where id = 1")
    lines, errors = pull.pull(conn, tmp_path, NOW)
    assert (
        lines == ["策略 2：写好了，PAPER"]
        and "策略 1：ValueError：登记库里的模块和它的哈希对不上" in errors[0]
    )
    assert os.listdir(tmp_path / "strategies.d") == ["2"]


def test_live_without_an_approval_in_the_registry_is_an_error(conn, paper, tmp_path):
    paper()
    conn.execute("update candidate set stage = 'LIVE'")  # 绕过 record_approval 直接改库
    lines, errors = pull.pull(conn, tmp_path, NOW)
    assert lines == [] and "没有对应的批准" in errors[0]


def test_demotion_is_recorded_before_the_directory_changes(conn, paper, tmp_path, monkeypatch):
    cid = paper()
    signed(conn, cid)
    run(conn, tmp_path)
    store.set_stage(conn, cid, "PAPER", who="decay", why="")

    def crash(*a):
        raise KeyboardInterrupt("断电")

    monkeypatch.setattr(pull, "write_strategy", crash)
    with pytest.raises(KeyboardInterrupt):
        pull.pull(conn, tmp_path, NOW)
    assert pull.last_demotion(tmp_path, 1) == NOW and manifest(tmp_path)["mode"] == "live"


def test_readers_never_see_a_half_written_or_missing_directory(tmp_path):
    folder = tmp_path / "1"
    pull.write_strategy(folder, {"a": b"0", "b": b"0"})
    stop, seen, bad = threading.Event(), set(), []

    def reader():
        while not stop.is_set():
            try:
                fd = os.open(folder, os.O_RDONLY)  # trader 也是先拿目录句柄再读
            except OSError as e:
                bad.append(repr(e))
                return
            try:
                parts = []
                for name in ("a", "b"):
                    f = os.open(name, os.O_RDONLY, dir_fd=fd)
                    parts.append(os.read(f, 100))
                    os.close(f)
                if parts[0] != parts[1]:
                    bad.append(parts)
                seen.add(parts[0])
            except FileNotFoundError:
                pass  # 这里写得飞快，手里那套已经被下下次写删了。真实间隔是一分钟，碰不上
            finally:
                os.close(fd)

    t = threading.Thread(target=reader)
    t.start()
    for i in range(300):
        pull.write_strategy(folder, {"a": b"%d" % i, "b": b"%d" % i})
    stop.set()
    t.join()
    assert bad == [] and len(seen) > 1


def test_leftovers_of_a_crash_are_cleaned_up(tmp_path):
    (tmp_path / ".tmp-1").mkdir()
    (tmp_path / ".tmp-1/junk").write_text("x")
    pull.write_strategy(tmp_path / "1", {"a": b"1"})
    assert os.listdir(tmp_path) == ["1"] and os.listdir(tmp_path / "1") == ["a"]


def test_payload_survives_the_round_trip_byte_for_byte(conn, paper, tmp_path):
    cid = paper()
    payload = keys.make_payload(sha256="a", stage="LIVE_SMALL", strategy_id=1, account_id=7, max_capital=1,
                                max_leverage_bp=1, issued_at_ns=1, expires_at_ns=2)  # fmt: skip
    store.record_approval(
        conn, cid, payload=payload, signature="00", key_id="k", who="子", was="PAPER"
    )
    run(conn, tmp_path)
    assert json.loads((tmp_path / "strategies.d/1/approval.json").read_text())["payload"] == payload


@pytest.mark.parametrize("name", ["../demotions", "{tmp}/victim", "3", "0", "-1", "2147483648"])
def test_a_hostile_registry_cannot_reach_outside_its_directory(conn, paper, tmp_path, name):
    """登记库被攻破：策略号写成路径，想挪走本机的降级记录，让降级前的旧签名复活。"""
    root, victim = tmp_path / "root", tmp_path / "victim"
    victim.mkdir()
    paper("a", 101)
    evil = paper("b", 102)
    run(conn, root)
    pull.record_demotion(root, 1, NOW)
    kind = "bigint" if name in ("0", "-1", "2147483648") else "text"
    conn.execute("alter table deployment alter column strategy_id drop identity")
    conn.execute(f"alter table deployment alter column strategy_id type {kind}")
    conn.execute("update deployment set strategy_id = %s where candidate_id = %s" if kind == "text" else
                 "update deployment set strategy_id = %s::bigint where candidate_id = %s", (name.format(tmp=tmp_path), evil))  # fmt: skip
    for stage in ("RETIRED", "PAPER"):
        conn.execute("update candidate set stage = %s where id = %s", (stage, evil))
        before = sorted(str(p) for p in tmp_path.rglob("*"))
        _, errors = pull.pull(conn, root, NOW + 1)
        assert any("不是正整数" in e for e in errors)
        assert sorted(str(p) for p in tmp_path.rglob("*")) == before
    assert pull.last_demotion(root, 1) == NOW


def test_lost_demotion_records_are_not_replaced_by_an_empty_directory(conn, paper, tmp_path):
    """补一个空目录等于说「没降过级」。"""
    paper()
    run(conn, tmp_path)
    (tmp_path / "demotions").rmdir()
    lines, errors = pull.pull(conn, tmp_path, NOW)
    assert lines == [] and "降级记录丢了" in errors[0] and not (tmp_path / "demotions").exists()


def test_a_broken_row_does_not_block_another_demotion(conn, paper, tmp_path):
    a, b = paper("a", 101), paper("b", 102)
    signed(conn, a)
    sign(conn, b, account=8, max_capital=1, max_leverage_bp=1)
    run(conn, tmp_path)
    conn.execute("update approval set payload = '{}' where candidate_id = %s", (a,))
    store.set_stage(conn, b, "PAPER", who="decay", why="")
    lines, errors = pull.pull(conn, tmp_path, NOW)
    assert lines == ["策略 2：写好了，PAPER"] and "策略 1：KeyError" in errors[0]
