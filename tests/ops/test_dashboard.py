"""看板和告警里的每条 SQL 都从 JSON 里取出来，在有样例数据的临时 schema 里真的跑一遍，和手算的数对。"""

import json
import operator
import os
import re
import uuid
from datetime import UTC, datetime, timedelta
from decimal import Decimal
from pathlib import Path

import pytest

from research.ops.__main__ import init
from research.registry import store

pytestmark = pytest.mark.skipif("QUANT_DATABASE_URL" not in os.environ, reason="需要 Postgres")

REPO = Path(__file__).parents[2]
GRAFANA = REPO / "deploy/research/grafana"
NOW = datetime.now(UTC)
TODAY = NOW.replace(hour=0, minute=0, second=0, microsecond=0)
D1 = datetime(2026, 12, 1, 10, 5, tzinfo=UTC)
D2 = datetime(2026, 12, 2, 0, 30, tzinfo=UTC)


@pytest.fixture
def conn():
    c = store.connect()
    schema = f"test_{uuid.uuid4().hex[:12]}"
    c.execute(f"create schema {schema}")
    c.execute(f"set search_path to {schema}")
    c.execute("set timezone to 'Asia/Shanghai'")  # 天和小时要按 UTC 切，不能跟着连接的时区走
    init(c)
    yield c
    c.execute(f"drop schema {schema} cascade")
    c.close()


def panels() -> dict[str, str]:
    dash = json.loads((GRAFANA / "dashboards/research.json").read_text())
    return {p["title"]: p["targets"][0]["rawSql"] for p in dash["panels"]}


def alerts() -> dict[str, dict]:
    groups = json.loads((GRAFANA / "provisioning/alerting/rules.json").read_text())["groups"]
    return {r["uid"]: r for g in groups for r in g["rules"]}


def run(conn, title: str, start=D1 - timedelta(days=1), end=D2 + timedelta(days=1)) -> list[tuple]:
    """$__timeFilter(列) 是 Grafana 的宏，展开成 列 between 起点 and 终点。"""
    sql, n = re.subn(r"\$__timeFilter\((\w+)\)", rf"\1 between '{start.isoformat()}' and '{end.isoformat()}'", panels()[title])  # fmt: skip
    assert "$" not in sql, "有没展开的宏"
    return [tuple(r.values()) for r in conn.execute(sql).fetchall()]


def candidate(conn, i: int, at, reject: str | None = None, stage="CANDIDATE") -> int:
    built = reject is None
    conn.execute(
        "insert into candidate (source_sha256, toolchain_sha256, source, status, reject_kind, wasm, wasm_sha256, stage, build_ms, created) "
        "values (%s, 't', 's', %s, %s, %s, %s, %s, 1, %s)",
        (str(i), "built" if built else "rejected", reject, b"w" if built else None, "w" if built else None, stage if built else None, at),
    )  # fmt: skip
    return conn.execute("select max(id) as id from candidate").fetchone()["id"]


def gate(conn, cand: int, n: int, passed: bool, at, env="new", **detail) -> None:
    conn.execute(  # 重跑时和 run_gates 一样：同一道门更新，别的行不动
        "insert into gate_result (candidate_id, gate, env_sha256, passed, detail, created) values (%s, %s, %s, %s, %s, %s) "
        "on conflict (candidate_id, gate, env_sha256) do update set passed = excluded.passed, detail = excluded.detail, created = excluded.created",
        (cand, n, env, passed, json.dumps(detail), at),
    )


def usage(conn, source: str, entry: str, cost: str, at) -> None:
    conn.execute("insert into llm_usage values (%s, 'r', %s, 'm', 10, 5, %s, %s)", (source, entry, cost, at))  # fmt: skip


def test_every_query_in_the_files_is_covered():
    """新加一块看板或一条告警，这里会先红，提醒补核对。"""
    assert set(panels()) == {
        "今天的预算用了多少", "今天花了 / 上限（美元）", "自检", "每天的费用（美元）", "agent 每天的步数和工具报错率",
        "每次运行", "每小时候选数", "候选停在哪里", "各道门的通过率，和平均花多少钱过一个", "提案",
    }  # fmt: skip
    assert set(alerts()) == {"budget-80", "budget-100", "data-gap", "evolve-stopped", "unit-failed", "strategy-demoted", "trade-host-silent"}  # fmt: skip


def test_empty_tables_do_not_break_any_panel(conn):
    for title in panels():
        run(conn, title)
    assert run(conn, "各道门的通过率，和平均花多少钱过一个")[0] == (1, "打分", 0, 0, None, None)


def test_cost_and_budget(conn):
    usage(conn, "harness", "1", "0.5", D1)
    usage(conn, "openevolve", "1", "1.25", D1)
    usage(conn, "openevolve", "2", "0.75", D1)
    usage(conn, "openevolve", "3", "2", D2)  # UTC 12-02 00:30，东八区也是 12-02，但零点不同
    day1, day2 = D1.replace(hour=0, minute=0), D2.replace(minute=0)
    assert run(conn, "每天的费用（美元）") == [
        (day1, "harness", Decimal("0.5")), (day1, "openevolve", Decimal(2)), (day2, "openevolve", Decimal(2)),
    ]  # fmt: skip
    usage(conn, "harness", "9", "2.5", TODAY)  # 上限默认 10
    assert run(conn, "今天的预算用了多少") == [(Decimal("0.25"),)]
    assert run(conn, "今天花了 / 上限（美元）") == [(Decimal("2.5"), Decimal(10))]


def test_runs_steps_and_error_rate(conn):
    def entry(run_id, i, at, model=None, tool=None, err=None, cost=None):
        conn.execute(
            "insert into agent_entry (run_id, entry_id, kind, at, skill, model, tool, is_error, cost) values (%s, %s, 'k', %s, 'sr', %s, %s, %s, %s)",
            (run_id, i, at, model, tool, err, cost),
        )

    entry("a", 1, D1)  # 用户的话：不是步数，也不是工具
    entry("a", 2, D1, model="m", cost="0.1")
    entry("a", 3, D1, tool="t", err=False)
    entry("a", 4, D1 + timedelta(minutes=5), model="m", cost="0.2")
    entry("a", 5, D1 + timedelta(minutes=6), tool="t", err=True)
    entry("a", 6, D1 + timedelta(minutes=6), tool="t", err=False)
    entry("a", 7, D1 + timedelta(minutes=7), tool="t", err=False)
    entry("b", 1, D2, model="m", cost=None)  # 不知道价格
    assert run(conn, "每次运行") == [
        ("b", "sr", D2, D2, 1, 0, 0, None, None),
        ("a", "sr", D1, D1 + timedelta(minutes=7), 2, 4, 1, Decimal("0.25"), Decimal("0.3")),
    ]
    assert run(conn, "agent 每天的步数和工具报错率") == [
        (D1.replace(hour=0, minute=0), 2, Decimal("0.25")), (D2.replace(minute=0), 1, None),
    ]  # fmt: skip


def test_candidates_gates_and_proposals(conn):
    usage(conn, "openevolve", "1", "6", D1)  # 从这时开始记账
    old = candidate(conn, 0, D1 - timedelta(hours=1), stage="ROBUST")  # 记账之前的，不摊成本
    gate(conn, old, 1, True, D1, score=1.0)
    gate(conn, old, 2, True, D1)
    gate(conn, old, 3, False, D1, failures=["锁箱段夏普 0.1"])

    for i, kind in enumerate(["source_check", "compile", "wasm_check"], 1):
        candidate(conn, i, D1, reject=kind)
    good = candidate(conn, 4, D1, stage="DEDUP")
    gate(conn, good, 1, False, D1, env="old", score=-1, failures=["分数低"])  # 旧环境的结果不算
    for n in (1, 2, 3, 4):
        gate(conn, good, n, True, D2, score=0.8)
    low = candidate(conn, 5, D1)
    gate(conn, low, 1, False, D1, score=None, failures=["只成交了 3 笔"])
    fuel = candidate(conn, 6, D2)
    gate(conn, fuel, 1, False, D2, failures=["回测失败：qs_on_bar 出错：wasm trap: all fuel consumed by WebAssembly"])  # fmt: skip
    trap = candidate(conn, 7, D2)  # 没过门，但自己的回测任务失败了
    conn.execute("insert into backtest (candidate_id, params, params_sha256, env_sha256, status, error) values (%s, '{}', '', '', 'failed', '回测失败：越界')", (trap,))  # fmt: skip
    candidate(conn, 8, D2)  # 还没过门
    weak = candidate(conn, 9, D2)
    gate(conn, weak, 1, True, D2, score=0.1)
    gate(conn, weak, 2, False, D2, failures=["成本乘 2 以后收益是 -1%"])

    hour = D1.replace(minute=0)
    assert run(conn, "每小时候选数") == [(hour - timedelta(hours=1), 1, 0), (hour, 2, 3), (D2.replace(minute=0), 4, 0)]  # fmt: skip
    stops = {name: (n, share) for name, n, share in run(conn, "候选停在哪里")}
    assert {k: n for k, (n, _) in stops.items()} == {
        "锁箱": 1, "源码检查": 1, "编译错": 1, "模块检查": 1, "过了": 1, "分数低": 1, "fuel 用完": 1,
        "运行出错": 1, "还没过门": 1, "不稳健": 1,
    }  # fmt: skip
    assert stops["锁箱"][1] == Decimal("0.1")
    # 门 1：old、good、weak 过，low、fuel 没过。记账之后的只有 good 和 weak，6 美元摊成 3
    rows = run(conn, "各道门的通过率，和平均花多少钱过一个")
    assert [r[:4] for r in rows] == [(1, "打分", 5, 3), (2, "稳健性", 3, 2), (3, "锁箱", 2, 1), (4, "去重", 1, 1), (5, "模拟盘", 0, 0)]  # fmt: skip
    assert [round(r[4], 4) for r in rows[:4]] == [
        Decimal("0.6"),
        Decimal("0.6667"),
        Decimal("0.5"),
        1,
    ]
    assert [r[5] for r in rows] == [3, 6, 6, 6, None]

    store.propose(conn, good, "赌动量")
    [(pid, _, cand, stage, score, why)] = run(conn, "提案")
    assert (pid, cand, stage, score, why) == (1, good, "DEDUP", Decimal("0.8"), "赌动量")


GATES = "各道门的通过率，和平均花多少钱过一个"


def test_a_failed_gate_voids_the_later_ones(conn):
    """重跑停在第一道没过的门，后面各道上次的行还在表里，不能再算成试过、通过。"""
    usage(conn, "openevolve", "1", "6", D1)
    c = candidate(conn, 1, D1, stage="ROBUST")
    for n in (1, 2, 3, 4):
        gate(conn, c, n, True, D1, score=0.8)
    gate(conn, c, 5, True, D1)
    assert [r[2:4] for r in run(conn, GATES)] == [(1, 1)] * 5
    gate(conn, c, 3, False, D2)  # 候选多了，锁箱的门槛变高，这次没过
    assert [r[2:4] + r[5:] for r in run(conn, GATES)] == [(1, 1, 6), (1, 1, 6), (1, 0, None), (0, 0, None), (0, 0, None)]  # fmt: skip
    assert [r[0] for r in run(conn, "候选停在哪里")] == ["锁箱"]


def test_the_paper_gate_does_not_hide_the_earlier_ones(conn):
    """模拟盘跑满十几天才判门 5，那时数据更新过，环境和门 1 到 4 不一样。"""
    c = candidate(conn, 1, D1, stage="PAPER")
    for n in (1, 2, 3, 4):
        gate(conn, c, n, True, D1, env="d1", score=0.8)
    gate(conn, c, 5, False, D2, env="d2")
    assert [r[2:4] for r in run(conn, GATES)] == [(1, 1)] * 4 + [(1, 0)]
    assert [r[0] for r in run(conn, "候选停在哪里")] == ["模拟盘"]


def test_the_loops_own_verdict_counts_until_the_gates_have_run(conn):
    """循环里的候选大多到不了晋级门，停在哪里只有它自己的打分表知道。"""

    def grade(cand, failure, at, env="e"):
        conn.execute("insert into evolve_eval (candidate_id, env_sha256, score, raw, failure, ms, created) values (%s, %s, 0, null, %s, 1, %s)", (cand, env, failure, at))  # fmt: skip

    def stops():
        return {name: n for name, n, _ in run(conn, "候选停在哪里")}

    for i, failure in enumerate(["trap", "fuel", "timeout", "no_score", None]):
        grade(candidate(conn, i, D1), failure, D1)
    assert stops() == {"运行出错": 1, "fuel 用完": 1, "超时": 1, "分数低": 1, "还没过门": 1}
    grade(candidate(conn, 9, D1, reject="compile"), "compile", D1)
    assert stops()["编译错"] == 1
    twice = candidate(conn, 10, D1)
    grade(twice, "timeout", D1, env="old")
    grade(twice, None, D2, env="new")  # 换了环境重评，过了
    assert stops()["超时"] == 1 and stops()["还没过门"] == 2
    grade(twice, "trap", D2 + timedelta(hours=1), env="newer")
    gate(conn, twice, 1, True, D2, score=0.8)  # 跑过晋级门的，只看晋级门
    gate(conn, twice, 2, False, D2)
    assert stops()["不稳健"] == 1 and stops()["运行出错"] == 1


def firing(conn, uid: str) -> set[str]:
    """按规则文件里写的算：condition 指到阈值表达式，表达式指到查询。每行一个告警实例，数字列过了阈值就是在报。"""
    rule = alerts()[uid]
    steps = {d["refId"]: d for d in rule["data"]}
    threshold = steps[rule["condition"]]
    assert threshold["datasourceUid"] == "__expr__" and threshold["model"]["type"] == "threshold"
    [condition] = threshold["model"]["conditions"]
    [limit] = condition["evaluator"]["params"]
    over = {"gt": operator.gt, "lt": operator.lt}[condition["evaluator"]["type"]]
    rows = conn.execute(steps[threshold["model"]["expression"]]["model"]["rawSql"]).fetchall()
    assert all(isinstance(r["value"], int) for r in rows)
    return {r.get("name", "*") for r in rows if over(r["value"], limit)}


def test_budget_alerts(conn):
    def used(cost):
        conn.execute("delete from llm_usage")
        usage(conn, "harness", "1", cost, TODAY)
        return bool(firing(conn, "budget-80")), bool(firing(conn, "budget-100"))

    assert used("7.99") == (False, False)
    assert used("8") == (True, False)
    assert used("10") == (True, True)
    conn.execute("delete from llm_usage")
    usage(conn, "harness", "1", "100", TODAY - timedelta(seconds=1))  # 昨天花的不算今天的
    assert not firing(conn, "budget-80")
    conn.execute("update llm_budget set daily_usd = 0")
    assert firing(conn, "budget-100")


def test_check_alerts(conn):
    def put(name, ok=True, age_min=0):
        conn.execute(
            "insert into ops_check values (%s, %s, '说明', now() - %s) on conflict (name) do update set ok = excluded.ok, at = excluded.at",
            (name, ok, timedelta(minutes=age_min)),
        )

    names = ["hl-record", "chain-index", "evolve", "units-data", "units-agent"]
    for n in names:
        put(n)
    rules = ("data-gap", "evolve-stopped", "unit-failed")
    assert [firing(conn, r) for r in rules] == [set(), set(), set()]
    assert {r[1] for r in run(conn, "自检")} == {"正常"}
    put("chain-index", ok=False)
    put("evolve", age_min=61)  # 检查自己停了
    put("units-agent", ok=False)
    assert [firing(conn, r) for r in rules] == [{"chain-index"}, {"evolve"}, {"units-agent"}]
    assert {r[0]: r[1] for r in run(conn, "自检")} == {
        "hl-record": "正常", "chain-index": "有问题", "evolve": "检查自己停了", "units-data": "正常", "units-agent": "有问题",
    }  # fmt: skip


def test_a_strategy_falling_out_of_live_is_reported_for_a_day(conn):
    now = datetime.now(UTC)
    cand = candidate(conn, 1, D1, stage="DEDUP")
    sid = store.start_paper(conn, cand, account_id=101, capital=10**12, leverage_bp=10_000, instruments=[1])  # fmt: skip
    assert firing(conn, "strategy-demoted") == set()  # 第一次进模拟盘不是降级
    conn.execute("update candidate set stage = 'LIVE_SMALL'")
    store.set_stage(conn, cand, "PAPER", who="decay", why="回撤 12.0% 超过了 9.0%")
    name = f"候选 {cand}，策略 {sid}"
    assert firing(conn, "strategy-demoted") == {name}
    sql = alerts()["strategy-demoted"]["data"][0]["model"]["rawSql"]
    # 文字列都会变成告警的标签，通知里看得到。同一个策略一天里降两次也只能有一行：标签重复 Grafana 会报错
    conn.execute("insert into stage_change (candidate_id, from_stage, to_stage, who, why) values (%s, 'LIVE', 'PAPER', 'decay', '又降了')", (cand,))  # fmt: skip
    assert conn.execute(sql).fetchall() == [{"name": name, "why": "又降了", "value": 1}]
    conn.execute("update stage_change set created = %s", (now - timedelta(hours=25),))
    assert firing(conn, "strategy-demoted") == set()


def test_a_silent_trade_host_is_reported_until_it_counts_as_retired(conn):
    """交易机整台没了，它自己的告警也跟着没了，只有这一条看得出来。每个账户单独看。"""
    assert firing(conn, "trade-host-silent") == set()  # 还没有交易机
    now = datetime.now(UTC).timestamp()
    for account, minutes in ((101, 1), (101, 300), (102, 12), (103, 25 * 60)):
        conn.execute("insert into live_equity values (%s, %s, 'paper', 1, 1, 0, 0)", (account, int((now - minutes * 60) * 1e9)))  # fmt: skip
    assert firing(conn, "trade-host-silent") == {"账户 102"}


def test_no_data_means_trouble_unless_that_is_normal():
    """采集和预算查不到数就是出事了；进化循环没有那一行，是人停的；没有策略被降级、没有账户在跑，本来就没有行。"""
    states = {uid: r["noDataState"] for uid, r in alerts().items()}
    assert {states.pop(u) for u in ("evolve-stopped", "strategy-demoted", "trade-host-silent")} == {
        "OK"
    }
    assert set(states.values()) == {"Alerting"}
    assert {r["execErrState"] for r in alerts().values()} == {"Alerting"}


def test_agent_entry_matches_the_exporter():
    """建表语句有两份（看板那台机器上没有 agent），必须一样。"""

    def ddl(path):
        body = re.search(r"create table if not exists agent_entry \((.*?)\n\)", (REPO / path).read_text(), re.S)[1]  # fmt: skip
        return re.sub(r"\s+", " ", body).strip()

    assert ddl("research/ledger/views.sql") == ddl("agent/src/export.ts")


def test_views_are_out_of_the_models_reach():
    """锁箱结果在这些视图里。给模型用的服务和循环里一个都不许出现。"""
    paths = [*(REPO / "research/mcp_server").rglob("*.py"), *(REPO / "research/evolve").rglob("*.py"), *(REPO / "agent/src").glob("*.ts"), *(REPO / "agent/skills").rglob("*.md")]  # fmt: skip
    assert paths
    views = re.findall(r"create view (\w+)", (REPO / "research/ledger/views.sql").read_text())
    assert len(views) == 9
    assert [p.name for p in paths if any(v in p.read_text() for v in views)] == []


def test_grafana_role_reads_what_it_shows_and_nothing_else(conn):
    """看板和告警用到的视图都要给它授权，漏一个，那块看板就空着、那条告警就因为查询出错一直响。

    角色是整个数据库共用的，已经有同名的就只在事务里临时用一下，最后全部回滚。
    """
    with conn.transaction(force_rollback=True):
        if not conn.execute("select from pg_roles where rolname = 'grafana'").fetchone():
            conn.execute("create role grafana")
        init(conn)
        conn.execute("set local role grafana")
        for title in panels():
            run(conn, title)
        for uid in alerts():
            firing(conn, uid)
        for sql in ("select * from candidate", "select * from gate_result", "delete from ops_check"):  # fmt: skip
            with pytest.raises(Exception, match="permission denied"), conn.transaction():
                conn.execute(sql)
