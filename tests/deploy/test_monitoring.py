"""告警和看板里用到的每个指标都真的存在。指标改了名字，告警不会报错，只会永远不响。

trader 的：起一个真的 trader（假行情），抓一份 /metrics 来比。没编 C++ 就跳过。
网关的：假网关只有一个指标，真网关要联网，所以去三家网关的源码里找这个名字。
守护进程的：按几个模块之间的约定比。
"""

import json
import re
import shutil
import subprocess
from pathlib import Path

import pytest

from deploy.trader.drill import TRADER, TRAP, Trader, until
from deploy.trader.events import text

REPO = Path(__file__).parents[2]
GRAFANA = REPO / "deploy/trader/grafana"
RULES = [r for g in json.loads((GRAFANA / "provisioning/alerting/rules.json").read_text())["groups"] for r in g["rules"]]  # fmt: skip
PANELS = json.loads((GRAFANA / "dashboards/trader.json").read_text())["panels"]
EXPRS = {f"告警 {r['uid']}": r["data"][0]["model"]["expr"] for r in RULES} | {
    f"看板 {p['title']} {t['refId']}": t["expr"] for p in PANELS for t in p.get("targets", [])
}

GUARD = {"account_ok", "last_ok_age_seconds", "query_failures_total", "equity", "day_start_equity", "day_loss_ratio",
         "tripped", "open_positions", "flatten_failures_total", "start_time_seconds"}  # fmt: skip
# 约定之外，守护进程自己多给的两个
GUARD |= {"check_ok", "state_save_failing"}
NODE = {"node_filesystem_avail_bytes", "node_timex_sync_status", "node_systemd_unit_state"}


def selectors(expr: str) -> list[tuple[str, dict[str, str]]]:
    """表达式里的每个指标，和它花括号里的条件。"""
    found = re.findall(r"\b((?:quant|node)_\w+|up)\b(?:\{([^}]*)\})?", expr)
    return [(name, dict(re.findall(r'(\w+)(?:=~|!~|!=|=)"([^"]*)"', where))) for name, where in found]  # fmt: skip


def base(name: str) -> str:
    return re.sub(r"_(bucket|sum|count)$", "", name)


@pytest.fixture(scope="module")
def page(tmp_path_factory):
    if not TRADER.exists():
        pytest.skip("先编好 build/release")
    with Trader(tmp_path_factory.mktemp("trader")) as t:
        t.deploy(3)
        t.start()
        # 每个账户、每个品种的指标要等接管完、有了第一份行情才有
        yield until("指标齐了", lambda: "quant_trader_position_diff{" in (m := t.http("metrics")) and "frame_to_queue" in m and m, 30)  # fmt: skip


def test_every_trader_metric_is_real(page):
    series = [(n, dict(re.findall(r'(\w+)="([^"]*)"', labels or ""))) for n, labels in re.findall(r"^(\w+)(?:\{(.*)\})? \S+$", page, re.M)]  # fmt: skip
    checked = set()
    for where, expr in EXPRS.items():
        for name, labels in selectors(expr):
            if not name.startswith("quant_trader_"):
                continue
            checked.add(name)
            same = [have for n, have in series if n == name]
            assert same, f"{where} 用了 {name}，/metrics 里没有"
            for key, want in labels.items():  # 正则的每一支都要对得上，写错一个阶段名也查得出来
                for one in want.split("|"):
                    assert any(re.fullmatch(one, h.get(key, "")) for h in same), f"{where}：{name} 没有 {key}={one}"  # fmt: skip
            for by in re.findall(r"by \(([^)]*)\)", expr):
                if len(selectors(expr)) == 1:
                    assert {b.strip() for b in by.split(",")} <= set(same[0]) | {"le"}, where
    assert len(checked) > 25


def test_every_gateway_metric_is_in_the_source():
    known = set()
    for path in (REPO / "libs/venues").glob("*/src/gateway.cpp"):
        known |= set(re.findall(r'"(?:quant_gateway_)?([a-z_]{8,})"', path.read_text()))
    used = {(w, base(n)) for w, e in EXPRS.items() for n, _ in selectors(e) if n.startswith("quant_gateway_")}  # fmt: skip
    assert len(used) > 10
    assert [(w, n) for w, n in used if n.removeprefix("quant_gateway_") not in known] == []


def test_other_metrics_are_agreed_ones():
    for where, expr in EXPRS.items():
        for name, labels in selectors(expr):
            if name.startswith("quant_guard_"):
                assert name.removeprefix("quant_guard_") in GUARD, where
            elif name.startswith("node_"):
                assert name in NODE, where
            elif name == "up":
                jobs = re.findall(r"job_name: (\w+)", (REPO / "deploy/trader/prometheus.yml").read_text())  # fmt: skip
                assert labels["job"] in jobs, where
            else:
                assert name.startswith(("quant_trader_", "quant_gateway_", "quant_events_recent")), where  # fmt: skip


def test_event_names_in_the_rules_are_ones_trader_writes():
    source = "".join(p.read_text() for p in (REPO / "apps/trader").glob("*.cpp"))
    kinds = {k for e in EXPRS.values() for n, w in selectors(e) if n == "quant_events_recent" for k in w["kind"].split("|")}  # fmt: skip
    assert len(kinds) == 10
    assert [k for k in kinds if f'.kind = "{k}"' not in source] == []


def test_labels_in_the_messages_survive_the_query():
    """sum by 之后只剩括号里的标签。文案里用了别的，收到的就是空白。"""
    has = {"quant_trader_heartbeat_age_seconds": {"thread"}}
    for r in RULES:
        expr = r["data"][0]["model"]["expr"]
        used = set(re.findall(r"\$labels\.(\w+)", json.dumps(r["annotations"])))
        by = [{b.strip() for b in x.split(",")} for x in re.findall(r"by \(([^)]*)\)", expr)]
        have = set.union(*by) if by else has.get(expr.split()[0], {"account", "strategy"})
        assert used <= have, r["uid"]


def test_rules_are_complete():
    assert len({r["uid"] for r in RULES}) == len(RULES)
    for r in RULES:
        assert r["annotations"]["summary"] and r["annotations"]["action"], r["uid"]
        assert r["labels"]["severity"] in ("page", "ticket")
        a, b = r["data"]
        assert r["condition"] == b["refId"] == "B" and b["model"]["expression"] == a["refId"] == "A"
        # 查不到数据时，只有专门盯监控的那一条响，别的不跟着一起响
        watch = r["uid"] == "monitoring-down"
        assert (r["noDataState"], r["execErrState"]) == (("Alerting",) * 2 if watch else ("OK", "KeepLast"))  # fmt: skip


# 架构文档 §9「必须告警的情况」，和守护进程、监控自己
MUST = {
    "任一线程心跳停止超过 5 秒": ["thread-stuck"], "重启": ["trader-restarted", "guard-restarted"], "行情陈旧": ["market-silent"],
    "对账差异": ["position-diff"], "熔断状态变化": ["circuit-stopped", "circuit-reduce-only", "venue-unavailable"],
    "策略 trap": ["circuit-reduce-only", "events"], "拒单率": ["venue-rejects"], "Unknown 订单": ["unknown-order"],
    "重连": ["gateway-reconnect"], "权益跌幅": ["equity-drop"], "守护进程触发、查不到、平不掉": ["guard-tripped", "guard-blind", "guard-not-flat"],
    "Prometheus 抓不到": ["monitoring-down", "trader-down", "guard-down"],
}  # fmt: skip


@pytest.mark.parametrize("why", MUST)
def test_what_must_alert_does(why):
    assert set(MUST[why]) <= {r["uid"] for r in RULES}


def test_expressions_are_well_formed():
    """promtool 不在的时候，至少括号要配对，直方图要先按 le 求和再算分位。"""
    for where, expr in EXPRS.items():
        assert expr.count("(") == expr.count(")") and expr.count("{") == expr.count("}"), where
        for call in re.findall(r"histogram_quantile\((.*)", expr):
            assert re.fullmatch(r"0\.\d+, sum by \(le, \w+\) \(rate\(\w+_bucket(\{[^}]*\})?\[5m\]\)\)\)", call), where  # fmt: skip


@pytest.mark.skipif(not shutil.which("promtool"), reason="没有 promtool")
def test_promtool_accepts_every_expression(tmp_path):
    rules = [{"record": f"x:{i}", "expr": e} for i, e in enumerate(EXPRS.values())]
    (tmp_path / "rules.json").write_text(json.dumps({"groups": [{"name": "x", "rules": rules}]}))
    subprocess.run(["promtool", "check", "rules", tmp_path / "rules.json"], check=True)
    subprocess.run(["promtool", "check", "config", "--syntax-only", REPO / "deploy/trader/prometheus.yml"], check=True)  # fmt: skip


def test_grafana_files_agree_with_each_other():
    uids = {d["model"]["datasource"]["uid"] for r in RULES for d in r["data"]} | {p["datasource"]["uid"] for p in PANELS if p["type"] != "row"}  # fmt: skip
    source = (GRAFANA / "provisioning/datasources/prometheus.yaml").read_text()
    assert uids == {"__expr__", "prometheus"} and "uid: prometheus" in source
    telegram = (GRAFANA / "provisioning/alerting/telegram.yaml").read_text()
    names = set(re.findall(r"\$(\w+)", telegram))
    example = (REPO / "deploy/research/grafana.env.example").read_text()
    assert names == {"TELEGRAM_BOT_TOKEN", "TELEGRAM_CHAT_ID"} and all(f"{n}=" in example for n in names)  # fmt: skip
    assert set(re.findall(r"receiver: (\w+)", telegram)) == set(re.findall(r"    name: (\w+)", telegram))  # fmt: skip
    boxes = [(p["gridPos"]["x"], p["gridPos"]["y"]) for p in PANELS]
    assert len(set(boxes)) == len(boxes) and all(p["gridPos"]["x"] + p["gridPos"]["w"] <= 24 for p in PANELS)  # fmt: skip


def test_event_text_matches_the_rule(tmp_path):
    line = text({("strategy_trapped", "strategy:3"): 2})  # 和规则里写的名字、标签一样
    assert line == '# TYPE quant_events_recent gauge\nquant_events_recent{kind="strategy_trapped",scope="strategy:3"} 2\n'  # fmt: skip


def test_a_trapped_strategy_shows_up_in_both_places(tmp_path):
    """真的崩一次：熔断指标和事件都要有，告警才响得了。最多等一个整分钟。"""
    if not TRADER.exists():
        pytest.skip("先编好 build/release")
    with Trader(tmp_path) as t:
        t.deploy(3, wasm=TRAP)
        t.start()
        until("崩了", lambda: any(e["kind"] == "strategy_trapped" for e in t.lines("event")))
        until("指标跟上", lambda: 'quant_trader_circuit{account="101",strategy="3"} 1' in t.http("metrics"), 10)  # fmt: skip
