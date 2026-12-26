import asyncio
import hashlib
import json
import os
import shutil
from datetime import date
from pathlib import Path

import numpy as np
import pytest
from mcp import Client

from research.data import colfile
from research.mcp_server.server import PAGE_MAX_BYTES, Config, create_server, env_fingerprint
from research.registry import build, store

REPO = Path(__file__).parents[2]
SEED = (REPO / "strategies/seed/src/lib.rs").read_text()
DAY_NS = 86_400_000_000_000
T0 = 1_735_689_600_000_000_000  # 2025-01-01 UTC
YEAR = 365 * DAY_NS
RESULT = {
    "metrics": {"total_return": 0.1, "sharpe": 1.5, "max_drawdown": -0.2},
    "range": {"first_ns": T0, "last_ns": T0 + YEAR},
    "trading": {"risk_rejects": 0},
}


class FakeRunner:
    """代替回测程序：写出和真程序同样格式的结果。"""

    def __init__(self, code=0, stderr="", fail=None, result=RESULT):
        self.result = result
        self.code, self.stderr, self.fail, self.calls = code, stderr, fail, 0

    def __call__(self, cfg, wasm, params, out):
        self.calls += 1
        if self.fail:
            raise self.fail
        if self.code in (0, 3):
            (out / "result.json").write_text(json.dumps({**self.result, "params_seen": params}))
            i64 = lambda *v: np.array(v, dtype="<i8")  # noqa: E731
            colfile.write_dataset(out / "equity", {
                "time_ns": i64(T0, T0 + 60_000_000_000, T0 + DAY_NS, T0 + 2 * DAY_NS),
                "equity": i64(1_000_000_000_000, 1_000_100_000_000, 1_010_000_000_000, 990_000_000_000),
            })  # fmt: skip
            n = 300
            colfile.write_dataset(out / "fills", {
                "ts_ns": T0 + np.arange(n, dtype="<i8") * 60_000_000_000,
                "instrument_id": np.ones(n, dtype="<i8"),
                "side": np.where(np.arange(n) % 2 == 0, 1, -1).astype("<i8"),
                "is_maker": np.ones(n, dtype="<i8"),
                "price": np.full(n, 5_001_010, dtype="<i8"),
                "qty": np.full(n, 100, dtype="<i8"),
                "fee": np.full(n, 250_050_500, dtype="<i8"),
            })  # fmt: skip
        return self.code, self.stderr


def fake_build(source):
    return build.Result(wasm=b"\0asm" + hashlib.sha256(source.encode()).digest())


@pytest.fixture
def cfg(tmp_path, database_url):
    refdata = tmp_path / "refdata.json"
    refdata.write_text(
        json.dumps(
            {
                "instruments": [
                    {
                        "id": 1,
                        "venue": "binance_um",
                        "kind": "perp",
                        "symbol": "BTCUSDT",
                        "price_exp": 2,
                        "qty_exp": 3,
                        "maker_fee": "0.0002",
                        "taker_fee": "0.0005",
                    }
                ]
            }
        )  # fmt: skip
    )
    return Config(
        database_url=database_url,
        lockbox_start=date(2026, 6, 1), data_dir=tmp_path / "data", refdata=refdata, runs_dir=tmp_path / "runs",
        build=fake_build, run_backtest=FakeRunner(), instruments={"binance_um": {"BTCUSDT": 1, "ETHUSDT": 2}},
    )  # fmt: skip


class Session:
    def __init__(self, cfg):
        self.cfg, self.server = cfg, create_server(cfg)

    def call(self, name, **args):
        async def go():
            async with Client(self.server) as client:
                return await client.call_tool(name, args)

        res = asyncio.run(go())
        text = "".join(getattr(c, "text", "") for c in res.content)
        return (None, text) if res.is_error else (res.structured_content, None)

    def ok(self, name, **args):
        value, error = self.call(name, **args)
        assert error is None, error
        return value

    def error(self, name, **args):
        value, error = self.call(name, **args)
        assert error is not None, value
        return error

    def sql(self, query, *params):
        with store.connect(self.cfg.database_url) as c:
            return c.execute(query, params).fetchall()


@pytest.fixture
def s(cfg):
    return Session(cfg)


RANGE = {"date_from": "2025-01-01", "date_to": "2026-01-01"}


def test_tools_are_query_compute_propose_only(s):
    async def go():
        async with Client(s.server) as client:
            return (await client.list_tools()).tools

    tools = asyncio.run(go())
    assert sorted(t.name for t in tools) == [
        "get_candidate", "get_job", "list_candidates", "list_datasets",
        "propose_review", "read_artifact", "start_backtest", "submit_candidate",
    ]  # fmt: skip
    assert all(t.output_schema for t in tools)


def test_same_source_twice_is_one_candidate(s):
    a, b = (
        s.ok("submit_candidate", source="fn a() {}"),
        s.ok("submit_candidate", source="fn a() {}"),
    )
    assert a == b and a["status"] == "built" and a["stage"] == "CANDIDATE"
    assert s.sql("select count(*) as n from candidate")[0]["n"] == 1


def test_rejected_source_comes_back_with_the_reason(s):
    row = s.ok("submit_candidate", source='const K: &str = include_str!("/etc/passwd");')
    assert row["status"] == "rejected" and row["reject_kind"] == "source_check"
    assert "include_str" in row["reject_detail"]
    assert "没有编译通过" in s.error("start_backtest", candidate_id=row["id"], **RANGE)


def test_backtest_into_the_lockbox_is_refused_before_anything_runs(s):
    cid = s.ok("submit_candidate", source="fn a() {}")["id"]
    for bad in ("2026-06-02", "2026-12-01", "2099-01-01"):
        assert "2026-06-01" in s.error(
            "start_backtest", candidate_id=cid, date_from="2025-01-01", date_to=bad
        )
    assert (
        s.cfg.run_backtest.calls == 0 and s.sql("select count(*) as n from backtest")[0]["n"] == 0
    )
    job = s.ok("start_backtest", candidate_id=cid, date_from="2025-01-01", date_to="2026-06-01")
    assert job["status"] == "done" and job["result"]["params_seen"]["to"] == "2026-06-01"


@pytest.mark.parametrize(
    "bad",
    [
        {"date_from": "2025-13-01", "date_to": "2026-01-01"},
        {"date_from": "2026-01-01", "date_to": "2026-01-01"},
        {**RANGE, "fee_mult": 0.5},
        {**RANGE, "slip_mult": 11},
        {**RANGE, "algo": "market"},
    ],
)
def test_bad_backtest_params_are_refused(s, bad):
    cid = s.ok("submit_candidate", source="fn a() {}")["id"]
    s.error("start_backtest", candidate_id=cid, **bad)
    assert s.cfg.run_backtest.calls == 0


def test_same_backtest_twice_runs_once(s):
    cid = s.ok("submit_candidate", source="fn a() {}")["id"]
    a = s.ok("start_backtest", candidate_id=cid, **RANGE)
    b = s.ok("start_backtest", candidate_id=cid, **RANGE, fee_mult=1, algo="passive")
    c = s.ok("start_backtest", candidate_id=cid, **RANGE, fee_mult=2)
    assert a == b and a["job_id"] != c["job_id"] and s.cfg.run_backtest.calls == 2
    assert (
        a["status"] == "done"
        and a["result"]["metrics"]["sharpe"] == 1.5
        and a["result"]["risk_blocked"] is False
    )
    assert a["artifacts"] == [f"job:{a['job_id']}:fills", f"job:{a['job_id']}:equity"]
    assert s.ok("get_job", job_id=a["job_id"]) == a


def test_job_left_queued_by_a_dead_server_is_picked_up_by_the_next_one(s):
    cid = s.ok("submit_candidate", source="fn a() {}")["id"]
    with store.connect(s.cfg.database_url) as c:  # 上一个服务进程登记完任务就没了
        job_id = store.enqueue_backtest(c, cid, {"from": "2025-01-01", "to": "2026-01-01", "fee_mult": 1.0, "slip_mult": 1.0, "algo": "passive"}, env_fingerprint(s.cfg))["id"]  # fmt: skip
    fresh = Session(s.cfg)
    assert fresh.ok("get_job", job_id=job_id)["status"] == "done"
    assert fresh.ok("start_backtest", candidate_id=cid, **RANGE)["job_id"] == job_id
    assert s.cfg.run_backtest.calls == 1


def test_a_new_dividend_table_makes_old_results_stale(s):
    before = env_fingerprint(s.cfg)
    s.cfg.refdata.with_name("corp_actions.json").write_text("{}")
    assert env_fingerprint(s.cfg) != before


def test_strategy_failure_is_recorded_and_not_rerun(s):
    s.cfg.run_backtest = FakeRunner(code=1, stderr="策略出错：fuel 用完")
    s2 = Session(s.cfg)
    cid = s2.ok("submit_candidate", source="fn a() {}")["id"]
    a = s2.ok("start_backtest", candidate_id=cid, **RANGE)
    assert a["status"] == "failed" and "fuel" in a["error"] and a["artifacts"] == []
    assert s2.ok("start_backtest", candidate_id=cid, **RANGE) == a and s.cfg.run_backtest.calls == 1


def test_risk_blocked_run_is_done_but_flagged(s):
    s.cfg.run_backtest = FakeRunner(code=3)
    s2 = Session(s.cfg)
    cid = s2.ok("submit_candidate", source="fn a() {}")["id"]
    assert s2.ok("start_backtest", candidate_id=cid, **RANGE)["result"]["risk_blocked"] is True


def test_environment_failure_leaves_the_job_queued_for_a_retry(s):
    s.cfg.run_backtest = FakeRunner(fail=FileNotFoundError("回测程序不见了"))
    s.cfg.wait_s = 2
    broken = Session(s.cfg)
    cid = broken.ok("submit_candidate", source="fn a() {}")["id"]
    job = broken.ok("start_backtest", candidate_id=cid, **RANGE)
    assert job["status"] == "queued"
    s.cfg.run_backtest = FakeRunner()
    assert Session(s.cfg).ok("get_job", job_id=job["job_id"])["status"] == "done"


def test_artifacts_are_paged(s):
    cid = s.ok("submit_candidate", source="fn a() {}\n// 第二行")["id"]
    job = s.ok("start_backtest", candidate_id=cid, **RANGE)["job_id"]
    assert (
        s.ok("read_artifact", artifact=f"candidate:{cid}:source")["text"] == "fn a() {}\n// 第二行"
    )
    assert s.ok("read_artifact", artifact=f"job:{job}:equity")["text"] == (
        "date,equity\n2025-01-01,10000.00000000\n2025-01-02,10100.00000000\n2025-01-03,9900.00000000"
    )
    first = s.ok("read_artifact", artifact=f"job:{job}:fills", limit=3)
    assert first["total_lines"] == 301 and first["next_offset"] == 3
    assert first["text"].splitlines() == [
        "time_utc,symbol,side,maker,price,qty,fee",
        "2025-01-01T00:00:00,BTCUSDT,buy,1,50010.10,0.100,2.50050500",
        "2025-01-01T00:01:00,BTCUSDT,sell,1,50010.10,0.100,2.50050500",
    ]
    seen, offset = [], 0
    while offset is not None:  # 一页一页读完，拼起来不多不少
        page = s.ok("read_artifact", artifact=f"job:{job}:fills", offset=offset, limit=500)
        assert len(page["text"].encode()) <= PAGE_MAX_BYTES
        seen += page["text"].splitlines()
        offset = page["next_offset"]
    assert len(seen) == 301 and seen[-1].startswith("2025-01-01T04:59:00")
    for bad in (
        "job:999:fills",
        "candidate:999:source",
        f"job:{job}:result",
        "../etc/passwd",
        "job:1/../../x:fills",
    ):
        s.error("read_artifact", artifact=bad)


def test_proposal_needs_a_finished_backtest_and_is_one_per_candidate(s):
    cid = s.ok("submit_candidate", source="fn a() {}")["id"]
    assert "回测" in s.error("propose_review", candidate_id=cid, rationale="动量")
    s.ok("start_backtest", candidate_id=cid, **RANGE)
    s.error("propose_review", candidate_id=cid, rationale="  ")
    a = s.ok("propose_review", candidate_id=cid, rationale="动量：趋势会延续")
    b = s.ok("propose_review", candidate_id=cid, rationale="换个说法")
    assert a == b and b["rationale"] == "动量：趋势会延续"
    assert s.sql("select count(*) as n from proposal")[0]["n"] == 1


def test_stages_past_gate_two_are_shown_as_in_review(s):
    cid = s.ok("submit_candidate", source="fn a() {}")["id"]
    for stage, shown in [
        ("ROBUST", "IN_REVIEW"),
        ("LOCKBOX", "IN_REVIEW"),
        ("PAPER", "IN_REVIEW"),
        ("LIVE", "IN_REVIEW"),
    ]:
        s.sql("update candidate set stage = %s where id = %s returning id", stage, cid)
        assert s.ok("get_candidate", candidate_id=cid)["stage"] == shown
        assert s.ok("list_candidates")["result"][0]["stage"] == shown


def test_get_candidate_lists_its_backtests(s):
    cid = s.ok("submit_candidate", source="fn a() {}")["id"]
    job = s.ok("start_backtest", candidate_id=cid, **RANGE)
    detail = s.ok("get_candidate", candidate_id=cid)
    assert detail["source_artifact"] == f"candidate:{cid}:source"
    assert detail["backtests"] == [
        {
            "job_id": job["job_id"],
            "status": "done",
            "params": job["params"],
            "total_return": 0.1,
            "sharpe": 1.5,
            "max_drawdown": -0.2,
            "outdated": False,
        }
    ]
    s.error("get_candidate", candidate_id=999)


def test_datasets_stop_at_the_lockbox(s):
    def bars(symbol, first, last):
        d = s.cfg.data_dir / "binance_um" / symbol / "bars"
        d.mkdir(parents=True)
        np.array([first, last], dtype="<i8").tofile(d / "open_time_ns.bin")

    nov30 = 1_796_083_200_000_000_000 - 60_000_000_000  # 2026-11-30 23:59
    bars("BTCUSDT", T0, nov30)  # 数据到 11 月底，但 6 月起是锁箱
    bars("ETHUSDT", 1_780_272_000_000_000_000, nov30)  # 2026-06-01 才开始：整段都在锁箱里
    (s.cfg.data_dir / "binance_um/BTCUSDT/funding").mkdir()
    (s.cfg.data_dir / "binance_um/BTCUSDT/funding/meta.json").write_text("{}")
    assert s.ok("list_datasets")["result"] == [
        {
            "venue": "binance_um",
            "symbol": "BTCUSDT",
            "instrument_id": 1,
            "bar_minutes": 1,
            "date_from": "2025-01-01",
            "date_to": "2026-06-01",
            "has_funding": True,
            "kind": "perp",
            "maker_fee": "0.0002",
            "taker_fee": "0.0005",
            "price_from": None,
        }
    ]


LOCKBOX_NS = 1_780_272_000_000_000_000  # 2026-06-01
MINUTE_NS = 60_000_000_000


def coins(cfg, spans):
    """照 spans 造几个币的行情边界和品种信息：名字 → （编号，第一根，最后一根）。"""
    entries = []
    for symbol, (i, first, last) in spans.items():
        folder = cfg.data_dir / "binance_um" / symbol / "bars"
        folder.mkdir(parents=True)
        np.array([first, last], dtype="<i8").tofile(folder / "open_time_ns.bin")
        entries.append({"id": i, "venue": "binance_um", "kind": "perp", "symbol": symbol, "price_exp": 2,
                        "qty_exp": 3, "maker_fee": "0.0002", "taker_fee": "0.0005", "members": [[first, None]]})  # fmt: skip
    cfg.refdata.write_text(json.dumps({"instruments": entries}))
    cfg.instruments = {"binance_um": {s: i for s, (i, *_) in spans.items()}}
    cfg.pool = frozenset(spans)


def test_the_coin_pool_is_one_row_and_says_nothing_about_when(cfg):
    end = LOCKBOX_NS + 100 * DAY_NS - MINUTE_NS
    coins(cfg, {
        "BTCUSDT": (1, T0, end),
        "OLDUSDT": (6, T0 + 30 * DAY_NS, T0 + 90 * DAY_NS),  # 锁箱之前就下架了
        "STAYUSDT": (7, T0 + 60 * DAY_NS, end),
        "LEAVEUSDT": (8, T0 + 60 * DAY_NS, LOCKBOX_NS + 20 * DAY_NS),  # 锁箱期里移出
        "NEWUSDT": (9, LOCKBOX_NS, end),  # 锁箱期才入选
    })  # fmt: skip
    btc, pool = Session(cfg).ok("list_datasets")["result"]
    assert btc["symbol"] == "BTCUSDT" and btc["date_to"] == "2026-06-01"
    assert pool["instrument_ids"] == {"BTCUSDT": 1, "OLDUSDT": 6, "STAYUSDT": 7, "LEAVEUSDT": 8}
    assert (pool["date_from"], pool["date_to"]) == ("2025-01-31", "2026-06-01")
    # 除了整个名单的起止，没有任何日期；锁箱期里的变化一个字都不出现
    rest = json.dumps({k: v for k, v in pool.items() if not k.startswith("date_")})
    assert "NEWUSDT" not in rest and "202" not in rest


def test_a_coin_that_only_joins_in_the_lockbox_looks_like_it_does_not_exist(cfg):
    coins(cfg, {"BTCUSDT": (1, T0, LOCKBOX_NS), "NEWUSDT": (9, LOCKBOX_NS, LOCKBOX_NS + DAY_NS)})
    seen = []

    class Spy(FakeRunner):
        def __call__(self, cfg, wasm, params, out):
            seen.append(json.loads(cfg.refdata.read_text())["instruments"])
            return super().__call__(cfg, wasm, params, out)

    cfg.run_backtest = Spy()
    s = Session(cfg)
    s.ok("start_backtest", candidate_id=s.ok("submit_candidate", source="fn a() {}")["id"], **RANGE)
    assert [i["id"] for i in seen[0]] == [1]  # 拿 9 去试，报错和拿 999 去试一样


def test_stock_contracts_look_like_they_do_not_exist(cfg):
    """上线早的几只在锁箱之前有行情。它们露出来，编号中间就空着锁箱期才入选的那几个。"""
    coins(cfg, {"BTCUSDT": (1, T0, LOCKBOX_NS), "SPYUSDT": (70, T0, LOCKBOX_NS)})
    cfg.pool = frozenset({"BTCUSDT"})
    seen = []

    class Spy(FakeRunner):
        def __call__(self, cfg, wasm, params, out):
            seen.append([i["id"] for i in json.loads(cfg.refdata.read_text())["instruments"]])
            return super().__call__(cfg, wasm, params, out)

    cfg.run_backtest = Spy()
    s = Session(cfg)
    assert "SPY" not in json.dumps(s.ok("list_datasets"))
    for source in ("fn a() {}", ROLLING):
        s.ok("start_backtest", candidate_id=s.ok("submit_candidate", source=source)["id"], **RANGE)
    assert seen == [[1], [1]]


ROLLING = "fn rolling_members(&self) -> bool {\n    true\n}"


@pytest.mark.parametrize(
    ("source", "sees"),
    [
        (ROLLING, [1, 17]),
        ("fn a() {}", [1]),
        (ROLLING.replace("true", "false"), [1]),
        ("// " + ROLLING.replace("\n", " "), [1]),  # 写在注释里的不算
    ],
)
def test_pool_coins_only_exist_for_rolling_strategies(cfg, source, sees):
    """不然拿一个名单币写一份普通策略，警告和报错会写出它哪天到哪天有行情。"""
    coins(
        cfg, {"BTCUSDT": (1, T0, LOCKBOX_NS), "OLDUSDT": (17, T0 + 30 * DAY_NS, T0 + 90 * DAY_NS)}
    )
    seen = []

    def engine(cfg, wasm, params, out):  # 真程序遇到没有的编号就是这么报的
        assert "members" not in cfg.refdata.read_text()  # 哪几个月在名单里，一个字都不能给
        seen.extend(i["id"] for i in json.loads(cfg.refdata.read_text())["instruments"])
        return 4, "回测失败：refdata 里没有策略要的品种 17"

    cfg.run_backtest = engine
    s = Session(cfg)
    job = s.ok("start_backtest", candidate_id=s.ok("submit_candidate", source=source)["id"], **RANGE)  # fmt: skip
    assert seen == sees and job["status"] == "failed"
    assert ("rolling_members" in job["error"]) == (17 not in sees)


def test_sixty_coins_fit_in_one_answer(cfg):
    ids = json.loads((REPO / "config/instruments.json").read_text())["binance_um"]
    names = json.loads((REPO / "config/universe.json").read_text())["members"]
    coins(cfg, {s: (ids[s], T0, LOCKBOX_NS) for s in names})
    cfg.run_backtest = FakeRunner(result={
        **RESULT, "rolling": {"close_outs": 31}, "missing_minutes": dict.fromkeys(names, 1234),
        "months": [{"period": "2025-01", "return": 0.123456789012345}] * 77,
    })  # fmt: skip
    s = Session(cfg)
    assert len(json.dumps(s.ok("list_datasets"), ensure_ascii=False).encode()) < 20_000
    job = s.ok("start_backtest", candidate_id=s.ok("submit_candidate", source="fn a() {}")["id"], **RANGE)  # fmt: skip
    assert len(json.dumps(job).encode()) < 20_000
    (warning,) = job["warnings"]
    assert "还有 58 个品种也缺" in warning


def test_results_are_not_reused_after_the_data_changes(cfg):
    s = Session(cfg)
    cid = s.ok("submit_candidate", source=SEED)["id"]
    old = s.ok("start_backtest", candidate_id=cid, **RANGE)
    assert s.ok("start_backtest", candidate_id=cid, **RANGE)["job_id"] == old["job_id"]
    assert old["warnings"] == []

    bars = cfg.data_dir / "binance_um/NEW/bars"
    bars.mkdir(parents=True)
    (bars / "close.bin").write_bytes(b"12345678")
    new = s.ok("start_backtest", candidate_id=cid, **RANGE)
    assert new["job_id"] != old["job_id"] and new["warnings"] == []
    assert "已经过时" in s.ok("get_job", job_id=old["job_id"])["warnings"][0]
    briefs = s.ok("get_candidate", candidate_id=cid)["backtests"]
    assert [(b["job_id"], b["outdated"]) for b in briefs] == [
        (old["job_id"], True),
        (new["job_id"], False),
    ]


def test_warnings_say_what_the_result_cannot_support(cfg):
    late = {
        **RESULT,
        "range": {"first_ns": T0 + 30 * DAY_NS, "last_ns": T0 + YEAR},
        "trading": {"risk_rejects": 2},
        "pool": {"impact_rejects": 5},
        "missing_minutes": {"BTCUSDT": 120},
        "price_proxy": {"BTC": "binance_um/BTCUSDT"},
    }
    cfg.run_backtest = FakeRunner(code=3, result=late)
    s = Session(cfg)
    cid = s.ok("submit_candidate", source=SEED)["id"]
    short, missing, blocked, proxy = s.ok("start_backtest", candidate_id=cid, **RANGE)["warnings"]
    assert "2025-01-31" in short
    assert "BTCUSDT" in missing and "120 分钟" in missing
    assert "2 次" in blocked and "5 次" in blocked
    assert "价格和成交量都借自 binance_um/BTCUSDT" in proxy
    assert "按成交量的绝对数量设门槛的，结论也不可信" in proxy and "只能看方向" in proxy

    s.cfg.run_backtest = FakeRunner()  # 数据齐、没拦过单、价格是自己的：没有警告
    clean = s.ok("submit_candidate", source=SEED + "//")["id"]
    assert s.ok("start_backtest", candidate_id=clean, **RANGE)["warnings"] == []


REAL = Config.from_env() if "QUANT_DATABASE_URL" in os.environ else None


VENUES = {
    "binance_um/ETHUSDT": 2,
    "hyperliquid/ETH": 5,
    "uniswap_v3_arb/WETHUSDC_500": 3,
}
needs_real = pytest.mark.skipif(
    REAL is None
    or shutil.which("cargo") is None
    or not REAL.backtest_bin.exists()
    or not all((REAL.data_dir / d).exists() for d in ("binance_um/BTCUSDT", *VENUES)),
    reason="需要 Rust 工具链、编好的回测程序和本机的行情数据",
)


@needs_real
def test_real_submit_backtest_and_read_results(cfg):
    cfg.build, cfg.run_backtest = REAL.build, REAL.run_backtest
    cfg.data_dir, cfg.refdata, cfg.wait_s = REAL.data_dir, REAL.refdata, 60
    s = Session(cfg)
    assert s.ok("list_datasets")["result"][0]["date_to"] == "2026-06-01"
    cid = s.ok("submit_candidate", source=SEED)
    assert cid["status"] == "built", cid["reject_detail"]
    job = s.ok(
        "start_backtest", candidate_id=cid["id"], date_from="2026-03-01", date_to="2026-06-01"
    )
    assert job["status"] == "done" and job["result"]["range"]["days"] == 92
    assert isinstance(job["result"]["metrics"]["sharpe"], float)
    assert len(json.dumps(job).encode()) < 20_000
    fills = s.ok("read_artifact", artifact=job["artifacts"][0], limit=2)
    assert fills["total_lines"] > 10 and fills["text"].splitlines()[1].startswith("2026-03-")
    assert s.ok("read_artifact", artifact=job["artifacts"][1])["total_lines"] == 93


@needs_real
def test_one_idea_on_three_venues(cfg):
    cfg.build, cfg.run_backtest = REAL.build, REAL.run_backtest
    cfg.data_dir, cfg.refdata, cfg.wait_s, cfg.instruments = (
        REAL.data_dir, REAL.refdata, 60, REAL.instruments,
    )  # fmt: skip
    s = Session(cfg)
    listed = {f"{d['venue']}/{d['symbol']}": d for d in s.ok("list_datasets")["result"]}
    days = {"date_from": "2024-12-02", "date_to": "2025-05-01"}

    def run(source, instrument_id):
        source = source.replace(
            "BTCUSDT: InstrumentId = 1", f"BTCUSDT: InstrumentId = {instrument_id}"
        )
        c = s.ok("submit_candidate", source=source)
        assert c["status"] == "built", c["reject_detail"]
        return s.ok("start_backtest", candidate_id=c["id"], **days)

    long_only = SEED.split("#[cfg(test)]")[0].replace("            -1.0\n", "            0.0\n")
    ranges = set()
    for name, instrument_id in VENUES.items():
        assert listed[name]["instrument_id"] == instrument_id
        job = run(long_only, instrument_id)
        assert job["status"] == "done", job["error"]
        ranges.add((job["result"]["range"]["first_ns"], job["result"]["range"]["last_ns"]))
        funding = float(job["result"]["equity"]["funding"])
        assert (funding == 0) == (listed[name]["kind"] == "spot")
        assert bool(job["warnings"]) == (listed[name]["price_from"] is not None)
    assert len(ranges) == 1  # 三个场所比的是同一段时间

    # 会做空的原版放到现货上：明确失败，报错说得出原因
    job = run(SEED, VENUES["uniswap_v3_arb/WETHUSDC_500"])
    assert job["status"] == "failed" and "不能是负数" in job["error"]
