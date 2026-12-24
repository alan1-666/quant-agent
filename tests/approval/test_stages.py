"""阶段流转：哪些程序能做，哪些要人；每次变更都留下历史。"""

import json
import re
import uuid
from pathlib import Path

import psycopg
import pytest

from research.registry import build, store

STAGES = ("CANDIDATE", "ROBUST", "LOCKBOX", "DEDUP", "PAPER", "LIVE_SMALL", "LIVE", "RETIRED")
GRANTS = Path(__file__).parents[2] / "research/live/grants.sql"


def stage(conn, cid):
    return store.get(conn, cid)["stage"]


def sign(conn, cid, to="LIVE_SMALL", account=7, **more):
    payload = json.dumps({"stage": to, "account_id": account, **more})
    store.record_approval(
        conn, cid, payload=payload, signature="00", key_id="k", who="子", was=stage(conn, cid)
    )


def test_programs_can_only_move_within_the_gates_into_paper_and_down(conn, paper):
    """逐一试 8×8 种走法，允许的只有这张表。"""
    gates = STAGES[:4]
    allowed = {(a, b) for a in gates for b in gates}
    allowed |= {("DEDUP", "PAPER"), ("LIVE_SMALL", "PAPER"), ("LIVE", "PAPER")}
    allowed |= {(s, s) for s in STAGES}  # 不动不算变更
    cid = paper()
    for a in STAGES:
        for b in STAGES:
            conn.execute("update candidate set stage = %s where id = %s", (a, cid))
            if (a, b) in allowed:
                store.set_stage(conn, cid, b, who="程序", why="")
                assert stage(conn, cid) == b
            else:
                with pytest.raises(ValueError, match="不能从"):
                    store.set_stage(conn, cid, b, who="程序", why="")
                assert stage(conn, cid) == a


def test_history_says_who_why_and_from_where(conn, paper):
    cid = paper()
    sign(conn, cid)
    sign(conn, cid, "LIVE")
    store.set_stage(conn, cid, "PAPER", who="decay", why="回撤太大")
    store.set_stage(conn, cid, "PAPER", who="decay", why="又查了一遍")  # 没变就不记
    store.retire(conn, cid, who="子", why="不做了")
    rows = conn.execute("select from_stage, to_stage, who, why from stage_change order by id").fetchall()  # fmt: skip
    assert [tuple(r.values()) for r in rows] == [
        ("CANDIDATE", "DEDUP", "gates", "过了 4 道门"),
        ("DEDUP", "PAPER", "start_paper", "过了门 4，模拟盘账户 101"),
        ("PAPER", "LIVE_SMALL", "子", "人工批准"),
        ("LIVE_SMALL", "LIVE", "子", "人工批准"),
        ("LIVE", "PAPER", "decay", "回撤太大"),
        ("PAPER", "RETIRED", "子", "不做了"),
    ]


def test_live_needs_an_approval_and_one_step_at_a_time(conn, paper):
    cid = paper()
    with pytest.raises(ValueError, match="不能从 PAPER 变成 LIVE"):
        sign(conn, cid, "LIVE")
    assert conn.execute("select count(*) as n from approval").fetchone()["n"] == 0  # 一起回滚
    sign(conn, cid, n=1)
    sign(conn, cid, n=2)  # 续签：阶段不变，用新的那份
    assert json.loads(store.deployments(conn)[0]["payload"])["n"] == 2
    store.retire(conn, cid, who="子", why="")
    with pytest.raises(ValueError, match="不能从 RETIRED"):
        sign(conn, cid)


def test_one_account_serves_one_strategy(conn, paper):
    a, b = paper("a", 101), paper("b", 102)
    with pytest.raises(ValueError, match="账户 102 已被占用"):
        paper("c", 102)
    sign(conn, a)
    with pytest.raises(ValueError, match=f"正给候选 {a} 用"):
        sign(conn, b)
    assert stage(conn, b) == "PAPER"
    store.set_stage(conn, a, "PAPER", who="decay", why="")
    sign(conn, b)  # a 退出实盘，账户让出来了
    store.retire(conn, a, who="子", why="")
    with pytest.raises(ValueError, match="账户 102 是模拟账户"):
        sign(conn, b, account=102)  # 一个编号在交易机上只能是模拟或实盘中的一种
    paper("d", 101)  # 下线以后模拟账户也让出来
    # 反方向也不行：实盘的编号拿去跑模拟，实盘那个就再也续不了签。降级以后也一样，交易机上它还是实盘账户
    with pytest.raises(ValueError, match="账户 7 签过实盘批准"):
        paper("e", 7)
    store.set_stage(conn, b, "PAPER", who="decay", why="")
    with pytest.raises(ValueError, match="账户 7 签过实盘批准"):
        paper("f", 7)
    assert len(store.deployments(conn)) == 3  # 部署的机会没用掉
    sign(conn, b)


def test_only_gate_four_survivors_enter_paper(conn):
    cid = store.submit(conn, "fn x() {}", build=lambda s: build.Result(wasm=b"\0asm"))["id"]
    with pytest.raises(ValueError, match="不能从 CANDIDATE 变成 PAPER"):
        store.start_paper(conn, cid, account_id=1, capital=1, leverage_bp=1, instruments=[1])
    assert store.deployments(conn) == []


def test_old_databases_learn_about_gate_five(conn, paper):
    cid = paper()
    conn.execute("alter table gate_result drop constraint gate_result_gate_check")
    conn.execute("alter table gate_result add constraint gate_result_gate_check check (gate between 1 and 4)")  # fmt: skip
    store.init_schema(conn)
    add = "insert into gate_result (candidate_id, gate, env_sha256, passed, detail) values (%s, %s, '', true, '{}')"
    conn.execute(add, (cid, 5))
    with pytest.raises(psycopg.errors.CheckViolation):
        conn.execute(add, (cid, 6))


def test_old_databases_get_the_daily_columns_of_the_lockbox(conn, paper):
    conn.execute("alter table lockbox_opening drop column daily, drop column end_ns")
    store.init_schema(conn)
    add = "insert into lockbox_opening (source_sha256, candidate_id, result, daily, end_ns) values ('x', %s, '{}', %s, 5)"
    conn.execute(add, (paper(), [0.1, -0.25]))
    store.init_schema(conn)  # 已经有的不动
    assert conn.execute("select daily from lockbox_opening").fetchone()["daily"] == [0.1, -0.25]
    # 老库里已经开过锁箱：不许留空，否则以后认不出它
    conn.execute("alter table lockbox_opening drop column daily, drop column end_ns")
    with pytest.raises(psycopg.errors.NotNullViolation):
        store.init_schema(conn)


@pytest.fixture
def roles(conn):
    """角色是整个数据库实例共用的，换成临时的名字再跑同一份脚本。"""
    tag = uuid.uuid4().hex[:8]
    names = {r: f"{r}_{tag}" for r in ("research", "trader")}
    script = re.sub(r"\b(research|trader)\b(?!/)", lambda m: names[m[1]], GRANTS.read_text())
    conn.execute(script)
    conn.execute(script)  # 可以反复跑
    yield names
    conn.execute("reset role")
    for r in names.values():
        conn.execute(f"drop owned by {r}")
        conn.execute(f"drop role {r}")


def test_trader_reads_the_registry_and_only_appends_results(conn, paper, roles):
    paper()
    conn.execute(f"set role {roles['trader']}")
    assert len(store.deployments(conn)) == 1 and store.wasm(conn, 1)
    event = "insert into live_event (boot, seq, ts_ns, kind, scope) values (1, 1, 1, 'x', 'all') on conflict do nothing"
    conn.execute(event)
    conn.execute(event)
    for sql in (
        "select * from live_event", "update live_event set kind = 'y'", "delete from live_event", "truncate live_event",
        "update candidate set stage = 'LIVE'", "insert into stage_change (candidate_id, from_stage, to_stage, who, why) values (1, 'a', 'b', 'c', 'd')",
        "delete from approval", "update deployment set capital = 1", "create table t (a int)",
    ):  # fmt: skip
        with pytest.raises(psycopg.errors.InsufficientPrivilege):
            conn.execute(sql)
    conn.execute("reset role")
    assert conn.execute("select count(*) as n from live_event").fetchone()["n"] == 1


def test_research_can_do_everything_it_needs(conn, paper, roles):
    conn.execute(f"set role {roles['research']}")
    store.init_schema(conn)  # MCP 服务每次启动都会调
    cid = paper()
    sign(conn, cid)
    store.set_stage(conn, cid, "PAPER", who="decay", why="")
    assert conn.execute("select count(*) as n from live_event").fetchone()["n"] == 0
