"""告警该响的时候会响，看板和告警里用到的每个指标都真的存在。
指标改了名字、阈值写错了，告警都不会报错，只会永远不响。

trader 的：起一个真的 trader（假行情），抓一份 /metrics 来比。没编 C++ 就跳过。
网关的：假网关只有一个指标，真网关要联网，所以去三家网关的源码里找这个名字。
守护进程的：按几个模块之间的约定比。
会不会响：给每条规则喂几个数，用 promql.py 算；再拿真的 trader 正常时、策略崩了时的整页指标算一遍全部规则。
"""

import json
import re
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

import pytest

from deploy.trader import events
from deploy.trader.drill import TRADER, TRAP, Trader, until
from tests.deploy.promql import STEP, evaluate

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


def ringing(page: str) -> set[str]:
    """整页指标摆在这里，哪些告警会响。只有一个时刻的数，所以看「最近涨了多少」的那些不会响，
    要持续一天多的那条（waiting-target）也不算。"""
    samples = {}
    for line in page.splitlines():
        if not line.startswith("#"):
            name, value = line.rsplit(" ", 1)
            samples[name] = [float(value)]
    return {r["uid"] for r in RULES if r["uid"] != "waiting-target" and any(v > 0 for v in evaluate(EXPRS[f"告警 {r['uid']}"], samples).values())}  # fmt: skip


def base(name: str) -> str:
    return re.sub(r"_(bucket|sum|count)$", "", name)


@pytest.fixture(scope="module")
def page(tmp_path_factory):
    if not TRADER.exists():
        pytest.skip("先编好 build/release")
    with Trader(tmp_path_factory.mktemp("trader")) as t:
        t.deploy(3)
        t.start().recovered()
        # 每个品种的指标要等有了第一份行情才有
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


# 规则和看板用到、这家网关却没有的指标，和为什么没有也行。三家合起来查的话，只要有一家有就过了：
# Hyperliquid 被限频曾经就这样一直没有数，也没人知道
ABSENT = {
    ("hyperliquid", "deadman_failures_total"): "没有计数，只写日志。续不上时新的限价单直接拒掉，已经挂着的到点由交易所撤",
    ("hyperliquid", "account_ready"): "它报的是 accounts_refused，同一条告警里两个都看",
    ("hyperliquid", "bad_frames_total"): "它叫 parse_errors_total，同一条告警里两个都看",
    ("hyperliquid", "feed_resets_total"): "只有链上才会回滚",
    ("hyperliquid", "unknown_orders_total"): "看板上只有币安这一条线；告警看的是 trader 自己的 order_timeouts_total",
    ("hyperliquid", "order_rtt_seconds"): "它叫 order_round_trip_seconds，看板两个都画",
    ("binance", "accounts_refused"): "它报的是 account_ready",
    ("binance", "accounts_without_dead_man"): "币安的倒计时撤单谁都能用",
    ("binance", "parse_errors_total"): "它叫 bad_frames_total",
    ("binance", "feed_resets_total"): "只有链上才会回滚",
    ("binance", "order_round_trip_seconds"): "它叫 order_rtt_seconds",
    ("uniswap_v3", "account_ready"): "链上没有持仓模式、杠杆这些要核对的，钱包能签名就能用",
    ("uniswap_v3", "accounts_refused"): "同上",
    ("uniswap_v3", "deadman_failures_total"): "链上没有挂单，用不着死人开关",
    ("uniswap_v3", "accounts_without_dead_man"): "同上",
    ("uniswap_v3", "bad_frames_total"): "节点答得不对就换下一个节点，算在 reconnects_total 里（只配了一个节点时没得换，也不计）",
    ("uniswap_v3", "parse_errors_total"): "同上",
    ("uniswap_v3", "unknown_orders_total"): "交易先写流水再发，重启后接着查，没有不知道结果的单",
    ("uniswap_v3", "order_rtt_seconds"): "它叫 order_round_trip_seconds",
}  # fmt: skip


def test_every_gateway_metric_is_in_the_source():
    used = {base(n).removeprefix("quant_gateway_") for e in EXPRS.values() for n, _ in selectors(e) if n.startswith("quant_gateway_")}  # fmt: skip
    assert len(used) > 10
    missing = set()
    for path in (REPO / "libs/venues").glob("*/src/gateway.cpp"):
        known = set(re.findall(r'"(?:quant_gateway_)?([a-z_]{8,})"', path.read_text()))
        missing |= {(path.parents[1].name, n) for n in used - known}
    assert missing - ABSENT.keys() == set(), "这家网关没有这个指标，告警和看板上永远没有数"
    assert ABSENT.keys() - missing == set(), "已经有了，从例外表里删掉"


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
                assert name.startswith(("quant_trader_", "quant_gateway_")) or name in ("quant_events_recent", "quant_circuit_latched"), where  # fmt: skip


def test_event_names_in_the_rules_are_ones_trader_writes():
    source = "".join(p.read_text() for p in (REPO / "apps/trader").glob("*.cpp"))
    kinds = {k for e in EXPRS.values() for n, w in selectors(e) if n == "quant_events_recent" for k in w["kind"].split("|")}  # fmt: skip
    assert len(kinds) == 12
    assert [k for k in kinds if not re.search(rf'\.kind = [^,\n]*"{k}"', source)] == []


def test_labels_in_the_messages_survive_the_query():
    """sum by 之后只剩括号里的标签。文案里用了别的，收到的就是空白。"""
    has = {"quant_circuit_latched": {"account", "strategy", "scope", "reason"}}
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
        # 表达式只给出 0 和 1（或者大于 0 的数），阈值都写在表达式里；要持续多久才响，最多等十分钟
        assert [c["evaluator"] for c in b["model"]["conditions"]] == [{"type": "gt", "params": [0]}]
        # 日线策略重启以后要等到下一个 00:00 UTC 才开口，短于一天的话每次部署都会报
        assert r["for"] in (("25h",) if r["uid"] == "waiting-target" else ("0s", "30s", "1m", "2m", "5m", "10m"))  # fmt: skip


# 架构文档 §9「必须告警的情况」，和守护进程、监控自己
MUST = {
    "任一线程心跳停止超过 5 秒": ["thread-stuck"], "重启": ["trader-restarted", "guard-restarted"], "行情陈旧": ["market-silent"],
    "对账差异": ["position-diff"], "熔断状态变化": ["circuit-stopped", "circuit-reduce-only", "venue-unavailable"],
    "策略 trap": ["circuit-reduce-only"], "拒单率": ["venue-rejects"], "Unknown 订单": ["unknown-order"],
    "重连": ["gateway-reconnect"], "权益跌幅": ["equity-drop"], "守护进程触发、查不到、平不掉": ["guard-tripped", "guard-blind", "guard-not-flat"],
    "Prometheus 抓不到": ["monitoring-down", "trader-down", "guard-down"],
}  # fmt: skip


A, G, V = '{account="101",strategy="3"}', '{account="101"}', '{venue="binance_um",stream="market"}'
T, Q, W = "quant_trader_", "quant_guard_", "quant_gateway_"
LATCHED = 'quant_circuit_latched{account="101",strategy="3",scope="strategy:3",reason="day_loss"}'
EVENT = 'quant_events_recent{kind="%s",scope="strategy:3"}'
DISK = 'node_filesystem_avail_bytes{fstype="ext4",mountpoint="%s"}'
BARS = T + 'latency_seconds_count{stage="frame_to_queue",venue="binance_um"}'
# 规则、该响的数、不该响的数。每 5 秒一个，最后一个是现在。数都贴着阈值取，阈值改了就会红
CASES = [
    ("trader-down", {'up{job="trader"}': [0]}, {'up{job="trader"}': [1], 'up{job="guard"}': [0]}),
    ("trader-restarted", {T + "boot_seconds": [1, 2]}, {T + "boot_seconds": [2, 2]}),
    ("trader-flapping", {T + "boot_seconds": [1, 2, 3, 4]}, {T + "boot_seconds": [1, 2, 3]}),
    ("thread-stuck", {T + 'heartbeat_age_seconds{thread="core"}': [5.1, 0.1]}, {T + 'heartbeat_age_seconds{thread="core"}': [4.9, 0.1]}),
    ("state-save", {T + "state_save_failing": [1]}, {T + "state_save_failing": [0]}),
    ("circuit-stopped", {T + "circuit" + A: [2], T + "phase" + A: [1]}, {T + "circuit" + A: [2], T + "phase" + A: [0]}),  # 刚重启，还在接管
    ("circuit-stopped", {T + "circuit" + A: [3], T + "phase" + A: [2]}, {T + "circuit" + A: [1], T + "phase" + A: [2]}),
    ("circuit-reduce-only", {LATCHED: [1]}, {T + "circuit" + A: [1], T + "phase" + A: [1]}),  # 重启后等第一个目标，不用叫人
    ("venue-unavailable", {T + "circuit" + A: [4]}, {T + "circuit" + A: [3]}),
    ("equity-drop", {T + "day_start" + A: [100], T + "equity" + A: [97.9]}, {T + "day_start" + A: [100], T + "equity" + A: [98.1]}),
    ("position-diff", {T + 'position_diff{account="101",instrument="1"}': [-1]}, {T + 'position_diff{account="101",instrument="1"}': [0]}),
    ("venue-rejects", {T + "venue_rejects_total" + A: [0, 5], T + "orders_total" + A: [0, 20]}, {T + "venue_rejects_total" + A: [0, 5], T + "orders_total" + A: [0, 30]}),
    ("venue-rejects", {T + "venue_rejects_total" + A: [0, 9], T + "orders_total" + A: [0, 9]}, {T + "venue_rejects_total" + A: [0, 4], T + "orders_total" + A: [0, 4]}),
    ("unknown-order", {T + "order_timeouts_total" + A: [0, 1]}, {T + "order_timeouts_total" + A: [1, 1]}),
    ("stuck-recovering", {T + "phase" + A: [0]}, {T + "phase" + A: [1]}),
    ("market-silent", {BARS: [7, 7, 7]}, {BARS: [7, 7, 8]}),
    ("gateway-reconnect", {W + "reconnects_total" + V: [0, 1]}, {W + "reconnects_total" + V: [1, 1]}),
    ("gateway-flapping", {W + "reconnects_total" + V: [0, 6]}, {W + "reconnects_total" + V: [0, 5]}),
    ("account-not-ready", {W + "account_ready" + V: [0]}, {W + "account_ready" + V: [1]}),
    ("account-not-ready", {W + "accounts_refused" + V: [1]}, {W + "accounts_refused" + V: [0]}),
    ("dead-man", {W + "deadman_failures_total" + V: [0, 1]}, {W + "deadman_failures_total" + V: [1, 1]}),
    ("events-page", {EVENT % "demotion_not_recorded": [1]}, {EVENT % "restart": [1]}),
    ("guard-down", {'up{job="guard"}': [0]}, {'up{job="guard"}': [1], 'up{job="trader"}': [0]}),
    ("guard-restarted", {Q + "start_time_seconds": [1, 2]}, {Q + "start_time_seconds": [2, 2]}),
    ("guard-blind", {Q + "last_ok_age_seconds" + G: [61]}, {Q + "last_ok_age_seconds" + G: [59]}),
    ("guard-cannot-act", {Q + "check_ok" + G: [0]}, {Q + "check_ok" + G: [1]}),
    ("guard-tripped", {Q + "tripped" + G: [1]}, {Q + "tripped" + G: [0]}),
    ("guard-not-flat", {Q + "tripped" + G: [1], Q + "open_positions" + G: [1]}, {Q + "tripped" + G: [1], Q + "open_positions" + G: [0]}),
    ("guard-flatten-failed", {Q + "flatten_failures_total" + G: [0, 1]}, {Q + "flatten_failures_total" + G: [1, 1]}),
    ("guard-near-limit", {Q + "day_loss_ratio" + G: [0.041], Q + "tripped" + G: [0]}, {Q + "day_loss_ratio" + G: [0.039], Q + "tripped" + G: [0]}),
    ("guard-save", {Q + "state_save_failing": [1]}, {Q + "state_save_failing": [0]}),
    ("monitoring-down", {'up{job="node"}': [0]}, {'up{job="node"}': [1], 'up{job="trader"}': [0]}),
    ("disk-low", {DISK % "/": [4.9e9]}, {DISK % "/": [5.1e9], DISK % "/boot/efi": [1e8]}),
    ("clock", {"node_timex_sync_status": [0]}, {"node_timex_sync_status": [1]}),
]  # fmt: skip


def test_what_must_alert_has_rules_and_cases():
    pages = {r["uid"] for r in RULES if r["labels"]["severity"] == "page"}
    assert set(sum(MUST.values(), [])) | pages == {uid for uid, _, _ in CASES}


@pytest.mark.parametrize("uid, ring, quiet", CASES, ids=[c[0] for c in CASES])
def test_rules_ring_when_they_should_and_only_then(uid, ring, quiet):
    expr = EXPRS[f"告警 {uid}"]
    assert [v > 0 for v in evaluate(expr, ring).values()] == [True]
    assert not any(v > 0 for v in evaluate(expr, quiet).values())


@pytest.mark.skipif(not shutil.which("promtool"), reason="没有 promtool")
def test_promtool_gets_the_same_answers(tmp_path):
    """promql.py 是照着文档写的，这里让真的 Prometheus 引擎把同样的例子再算一遍。"""
    # evaluation_interval 要写：promtool 按它一步步装样本，默认 1 分钟，几秒内的例子就只装得进第一个
    tests = []
    for uid, *both in CASES:
        for samples in both:
            expr, n = EXPRS[f"告警 {uid}"], max(map(len, samples.values()))
            want = [{"labels": "{" + ",".join(f'{k}="{v}"' for k, v in sorted(have)) + "}", "value": value} for have, value in evaluate(expr, samples).items()]  # fmt: skip
            tests.append({"interval": f"{STEP}s", "input_series": [{"series": k, "values": " ".join(map(str, v))} for k, v in samples.items()],
                          "promql_expr_test": [{"expr": expr, "eval_time": f"{(n - 1) * STEP}s", "exp_samples": want}]})  # fmt: skip
    (tmp_path / "test.json").write_text(
        json.dumps({"rule_files": [], "evaluation_interval": f"{STEP}s", "tests": tests})
    )
    subprocess.run(["promtool", "test", "rules", tmp_path / "test.json"], check=True)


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


def everything(t: Trader) -> str:
    """trader 的指标页，加上 events.py 补的那两样。"""
    return t.http("metrics") + events.text(events.recent(t.root / "results", time.time()), events.latched(t.state()))  # fmt: skip


def test_a_healthy_trader_rings_nothing(page):
    assert ringing(page) == set()


def test_a_trapped_strategy_rings_even_before_its_first_target(tmp_path):
    """真的崩一次。它一个目标都没给出来，账户还停在「等第一个目标」，这时候也要响；杀掉重启以后接着响。"""
    if not TRADER.exists():
        pytest.skip("先编好 build/release")
    with Trader(tmp_path) as t:
        t.deploy(3, wasm=TRAP)
        t.start()
        until("崩了", lambda: any(e["kind"] == "strategy_trapped" for e in t.lines("event")))
        until(
            "熔断锁住",
            lambda: any(c["latched"] == "reduce_only" for c in t.state()["circuits"]),
            30,
        )
        assert t.account()["phase"] == "waiting_target"
        assert ringing(everything(t)) == {"circuit-reduce-only", "events"}
        t.saved(3)
        t.stop(signal.SIGKILL)
        t.start().recovered()
        assert "circuit-reduce-only" in ringing(everything(t))
        # 真的程序跑一遍，写出来的和上面算的一样
        run = [sys.executable, events.__file__, tmp_path / "results", f"http://127.0.0.1:{t.port}/state", tmp_path / "quant.prom"]  # fmt: skip
        subprocess.run(run, check=True)
        assert LATCHED.replace("day_loss", "strategy_trap") + " 1\n" in (tmp_path / "quant.prom").read_text()  # fmt: skip
    # trader 不在了：事件照样数，熔断那一项没有，不能拿旧的充数
    r = subprocess.run(run, check=True, capture_output=True, text=True)
    text = (tmp_path / "quant.prom").read_text()
    assert "strategy_trapped" in text and "quant_circuit_latched{" not in text and "问不到" in r.stderr  # fmt: skip


def test_a_lock_counts_for_every_account_under_it():
    def circuit(scope: str, latched: str = "halted") -> dict:
        return {"scope": scope, "latched": latched, "automatic": "reduce_only", "reason": "manual"}

    accounts = [{"account_id": 101, "strategy_id": 3, "venue": "binance_um"}, {"account_id": 201, "strategy_id": 4, "venue": "hyperliquid"}]  # fmt: skip
    for scope, want in (("all", {101, 201}), ("venue:hyperliquid", {201}), ("account:101", {101}), ("strategy:4", {201})):  # fmt: skip
        out = events.latched({"accounts": accounts, "circuits": [circuit(scope)]})
        assert {k[0] for k in out} == want and set(out.values()) == {2}
    # 只有自动的那一半，是在等第一个目标，没有锁
    assert events.latched({"accounts": accounts, "circuits": [circuit("account:101", "active")]}) == {}  # fmt: skip


def test_events_text_escapes_what_it_is_given():
    text = events.text({("strategy_rejected", 'strategy:a"b'): 2}, {})
    assert 'quant_events_recent{kind="strategy_rejected",scope="strategy:a\\"b"} 2\n' in text
