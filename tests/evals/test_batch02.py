"""第二批策略：照 docs/research/batch-02.md 的规则用 numpy 再写一遍，在造出来的多币种行情上逐日核对。

写法故意和 Rust 不同：整段历史排成「币 × 天」的表一次算完，某天某币没攒够就是 nan。
"""

import asyncio
import json
import os
import re
import shutil
import subprocess
import uuid
from dataclasses import replace
from datetime import date

import numpy as np
import pytest
import synth
from mcp import Client

from agent.evals import grade
from research.batch02 import run as batch
from research.data import colfile
from research.gates import evaluate as ev
from research.gates import gates, params
from research.mcp_server.server import Config, create_server
from research.registry import store

SOURCES = {p.stem: p.read_text() for p in sorted((grade.REPO / "research/batch02").glob("*.rs"))}
IDS = synth.IDS
DAYS = synth.DAYS
needs_engine = pytest.mark.skipif(
    not grade.BACKTEST.exists() or not shutil.which("cargo"), reason="需要编好的回测程序和 Rust 工具链"
)  # fmt: skip


class Table:
    """「币 × 天」的日线。has：这天有没有日线；run：到这天为止连续有几根；online：收盘时还在不在线。"""

    def __init__(self, data):
        n = len(IDS)
        t0 = int(np.datetime64(synth.START, "ns").astype("i8"))
        self.t = t0 + np.arange(1, DAYS + 1) * synth.DAY
        self.close, self.usd = np.full((n, DAYS), np.nan), np.full((n, DAYS), np.nan)
        self.funding = np.zeros((n, DAYS), dtype="i8")
        self.online = np.zeros((n, DAYS), dtype=bool)
        for k, i in enumerate(IDS):
            folder = data / f"binance_um/C{i:02d}USDT"
            bars, f = colfile.read_dataset(folder / "bars"), colfile.read_dataset(folder / "funding")  # fmt: skip
            t = bars["open_time_ns"]
            day, minute = (t - t0) // synth.DAY, (t - t0) % synth.DAY // synth.MINUTE
            volume = np.bincount(day, weights=bars["volume"], minlength=DAYS)
            at = minute == 1439
            self.close[k, day[at]] = bars["close"][at] / 1e6
            self.usd[k] = volume * self.close[k]
            paid = np.searchsorted(f["funding_time_ns"], self.t, side="right") - 1
            self.funding[k] = f["rate"][paid]
            # 离下一根超过一天就算下线，最后一根之后也是；一直到回测结束都有数据的不算
            last = np.searchsorted(t, self.t) - 1
            ahead = np.append(t, np.iinfo("i8").max)[last + 1] - t[last]
            self.online[k] = (last >= 0) & ((ahead <= synth.DAY) | (self.t >= t0 + DAYS * synth.DAY))  # fmt: skip
        self.has = ~np.isnan(self.close)
        self.run = np.zeros((n, DAYS), dtype=int)
        for d in range(DAYS):
            self.run[:, d] = np.where(self.has[:, d], (self.run[:, d - 1] if d else 0) + 1, 0)

    def back(self, x, n):
        """n 天前的值。"""
        return np.concatenate([np.full((len(x), n), np.nan), x[:, : DAYS - n]], axis=1)

    def roll(self, x, n, fn):
        w = np.lib.stride_tricks.sliding_window_view(x, n, axis=1)
        return np.concatenate([np.full((len(x), n - 1), np.nan), fn(w)], axis=1)

    @property
    def r(self):
        return np.log(self.close / self.back(self.close, 1))


def sigma(w):
    return np.std(w, axis=-1, ddof=1)


def legs(score, spread=None):
    """每一天：最高的三成 +0.5，最低的三成 −0.5，每边按 spread 的比例分，不给就平分。"""

    def day(d, active):
        s = score[active, d]
        k = int(len(s) * 0.3) if len(s) >= 10 else 0
        order = np.argsort(-s, kind="stable")
        w = np.zeros(len(s))
        for pick, sign in ((order[:k], 0.5), (order[len(s) - k :], -0.5)):
            share = np.ones(k) if spread is None else spread[active, d][pick]
            w[pick] = sign * share / share.sum()
        return w

    return day


def momentum(n):
    return lambda b: legs(np.log(b.close / b.back(b.close, n)))


def scaled(b):
    s = b.roll(b.r, 28, sigma)
    return legs(np.log(b.close / b.back(b.close, 28)) / s, 1 / s)


def volume_shift(b):
    return legs(np.log(b.roll(b.usd, 7, lambda w: w.mean(-1)) / b.roll(b.usd, 28, lambda w: w.mean(-1))))  # fmt: skip


def residual(b):
    r = b.r

    def day(d, active):
        x = r[active, d - 27 : d + 1]
        # 带截距的最小二乘，和 Rust 里用协方差算的是同一条直线
        a = np.column_stack([np.ones(28), x.mean(0)])
        beta = np.linalg.lstsq(a, x.T, rcond=None)[0][1]
        score = np.full((len(IDS), DAYS), np.nan)
        score[active, d] = x.sum(1) - beta * x.mean(0).sum()
        return legs(score)(d, active)

    return day


def carry(b):
    total = np.concatenate([np.zeros((len(IDS), 6), "i8"), np.lib.stride_tricks.sliding_window_view(b.funding, 7, axis=1).sum(-1)], axis=1)  # fmt: skip

    def day(d, active):
        f = total[active, d]
        if len(f) < 10:
            return np.zeros(len(f))
        w = np.sign(f[None, :] - f[:, None]).sum(1)
        return w / max(np.abs(w).sum(), 1)

    return day


TWINS = {  # 名字：（独立实现，要连续几根日线才能参加，几天换一次仓）
    "mom-7": (momentum(7), 8, 7),
    "mom-28": (momentum(28), 29, 7),
    "mom-60": (momentum(60), 61, 7),
    "reversal-3": (lambda b: legs(-np.log(b.close / b.back(b.close, 3))), 4, 3),
    "funding-carry": (carry, 7, 7),
    "low-vol": (lambda b: legs(-b.roll(b.r, 28, sigma)), 29, 7),
    "mom-scaled": (scaled, 29, 7),
    "volume-shift": (volume_shift, 28, 7),
    "residual-mom": (residual, 29, 7),
    "lottery": (lambda b: legs(-b.roll(b.r, 28, lambda w: w.max(-1))), 29, 7),
}


def expected(b, twin, need, every, warmup):
    """每天收盘后各币的目标仓位。换仓日重算；掉了一根日线、要重新攒的归零；下线的归零。"""
    out, w = np.zeros((len(IDS), DAYS)), np.zeros(len(IDS))
    for d in range(DAYS):
        if b.has[:, d].any():  # 谁都没有日线的那天，什么都不会发生
            w = np.where(b.run[:, d] >= warmup, w, 0.0)
            if b.t[d] // synth.DAY % every == 0:
                active = np.flatnonzero(b.run[:, d] >= need)
                w = np.zeros(len(IDS))
                if len(active):
                    w[active] = twin(d, active)
        w = np.where(b.online[:, d], w, 0.0)
        out[:, d] = w
    return out


def test_every_number_can_be_perturbed():
    assert SOURCES.keys() == TWINS.keys() and 8 <= len(SOURCES) <= 10
    for name, source in SOURCES.items():
        assert params.loose_numbers(source) == [], name
        assert len(params.find(source)) >= 3, name


def test_the_pool_holds_only_coins_known_before_the_lockbox():
    members = json.loads((grade.REPO / "config/universe.json").read_text())["members"]
    ids = json.loads((grade.REPO / "config/instruments.json").read_text())["binance_um"]
    lockbox = json.loads((grade.REPO / "config/research.json").read_text())["lockbox_start"][:7]
    want = sorted(ids[s] for s, months in members.items() if months[0] < lockbox)
    for name, source in SOURCES.items():
        assert batch.pool_ids(source) == want == IDS, name


@pytest.fixture(scope="module")
def data(tmp_path_factory):
    return synth.write(tmp_path_factory.mktemp("coins"))


@pytest.fixture(scope="module")
def table(data):
    return Table(data)


def test_the_made_up_market_has_the_awkward_cases(table):
    b = table
    size = (b.run >= 29).sum(0)
    assert (size < 10).any() and size.max() >= 25  # 有时不够十个，有时很多
    came_back = [k for k in range(len(IDS)) if (np.diff(b.online[k].astype(int)) == 1).sum() > 1]
    lost_a_day = ((~b.has) & b.online).any(1)
    assert len(came_back) >= 5 and lost_a_day.sum() >= 10
    assert not b.has[:, 200].any()


@needs_engine
@pytest.mark.parametrize("name", TWINS)
def test_strategy_matches_the_written_rules(name, data, table, tmp_path):
    built = grade.compiled(SOURCES[name])
    assert built.wasm, built.detail
    (tmp_path / "s.wasm").write_bytes(built.wasm)
    p = subprocess.run(
        [grade.BACKTEST, "--strategy", tmp_path / "s.wasm", "--data", data, "--refdata", data.parent / "refdata.json", "--out", tmp_path],
        capture_output=True, text=True,
    )  # fmt: skip
    assert p.returncode in (0, 3), p.stderr
    t = colfile.read_dataset(tmp_path / "targets")
    got = grade.Targets({int(i): (t["ts_ns"][t["instrument_id"] == i], t["weight"][t["instrument_id"] == i]) for i in np.unique(t["instrument_id"])}, 0, 0)  # fmt: skip
    make, need, every = TWINS[name]
    # 资金费那个不靠 K 线预热，第一根就算能交易，七天是它自己数的
    want = expected(table, make(table), need, every, 1 if name == "funding-carry" else need)
    for k, i in enumerate(IDS):
        np.testing.assert_allclose(got.at(i, table.t), want[k], atol=1e-9, err_msg=f"{name} 品种 {i}")  # fmt: skip
    traded = np.abs(want).sum(0)
    assert (traded > 0.9).mean() > 0.4, "大部分时间空仓，等于没核对"
    assert np.abs(want).sum(0).max() <= 1 + 1e-9
    rebalanced = np.flatnonzero(np.diff(want, axis=1).any(0)) + 1
    assert np.abs(want[:, rebalanced].sum(0)).max() < 0.51  # 多空各半；掉线的最多歪掉一边


# ---- 打分、过门、出表，都用真的回测程序

LOCKBOX = date(2025, 3, 1)
needs_db = pytest.mark.skipif("QUANT_DATABASE_URL" not in os.environ, reason="需要 Postgres")


@pytest.fixture(scope="module")
def world(tmp_path_factory):
    """强者恒强的行情：动量应该走到第二道门，低波动不应该。"""
    data = synth.write(tmp_path_factory.mktemp("trend"), trend=0.1)
    schema, base = f"test_{uuid.uuid4().hex[:12]}", os.environ["QUANT_DATABASE_URL"]
    with store.connect(base) as c:
        c.execute(f"create schema {schema}")
    yield Config(
        database_url=f"{base}{'&' if '?' in base else '?'}options=-csearch_path%3D{schema}",
        lockbox_start=LOCKBOX, data_dir=data, refdata=data.parent / "refdata.json",
    )  # fmt: skip
    with store.connect(base) as c:
        c.execute(f"drop schema {schema} cascade")


@needs_engine
@needs_db
def test_scoring_adds_up_with_dozens_of_coins(world):
    assert ev.train_range(world) == (date(2024, 1, 1), LOCKBOX)  # 起点来自数据，不是写死的 2020
    wasm = grade.compiled(SOURCES["mom-28"]).wasm
    run = ev.backtest(world, wasm, *ev.train_range(world))
    t = run.result["trading"]
    assert run.result["rolling"]["close_outs"] >= 3 and ev.stuck(run.result) == ""
    assert run.end_ns == np.datetime64(LOCKBOX, "ns").astype("i8") and len(run.daily) == 425
    # 每笔交易的盈亏、资金费加起来就是总账：中途下线强平的、锁箱那天还拿着的都算对了
    e = {k: float(v) for k, v in run.result["equity"].items()}
    assert run.trades.sum() - e["funding"] == pytest.approx(e["final"] - e["initial"], abs=0.01)
    assert run.daily.sum() == pytest.approx(run.total, abs=1e-9)
    assert len(run.trades) > 100
    # 成本翻倍：交易几乎一样，手续费正好多一倍上下
    dear = ev.backtest(world, wasm, *ev.train_range(world), cost_mult=2)
    assert dear.total < run.total
    assert float(dear.result["equity"]["fees"]) == pytest.approx(2 * e["fees"], rel=0.1)
    assert t["maker_fills"] + t["taker_fills"] > 500


@needs_engine
@needs_db
def test_the_lockbox_covers_only_its_own_days(world):
    """名单里的币可能比别的品种先断，倒着数天数会把训练段算进来。"""
    wasm = grade.compiled(SOURCES["mom-28"]).wasm
    end = ev.data_range(world)[1]
    assert end == date(2025, 4, 25)
    with store.connect(world.database_url) as conn:
        store.init_schema(conn)
        cand = store.submit(conn, SOURCES["mom-28"], build=lambda s: grade.compiled(s))
        # 假装别的场所的数据还要长一个月
        got = gates.open_lockbox(world, conn, cand, wasm, date(2025, 5, 25))
        conn.execute("delete from lockbox_opening")
    whole = ev.backtest(world, wasm, date(2024, 1, 1), end)
    assert got["days"] == (end - LOCKBOX).days == 55
    assert got["sharpe"] == pytest.approx(ev.sharpe(whole.daily[-55:]))


@needs_engine
@needs_db
def test_one_command_scores_the_batch_and_leaves_the_lockbox_shut(world, tmp_path):
    out = tmp_path / "table.md"
    text = batch.main(world, ["mom-28", "low-vol"], out)
    assert out.read_text() == text
    rows = {line.split("|")[1].strip(): line for line in text.splitlines()[4:]}
    assert rows.keys() == {"mom-28", "low-vol"}
    assert "门 1" in rows["low-vol"] and "门 1" not in rows["mom-28"]
    with store.connect(world.database_url) as conn:
        assert conn.execute("select count(*) as n from lockbox_opening").fetchone()["n"] == 0
        two = conn.execute("select detail from gate_result where gate = 2").fetchone()["detail"]
    assert len(two["param_sharpes"]) == 8  # 四个参数各往两边改一次，名单里的编号不算参数
    assert batch.main(world, ["mom-28"], out).splitlines()[-1] == rows["mom-28"]


@needs_db
def test_a_coin_without_data_stops_the_batch(world, tmp_path):
    few = replace(world, refdata=tmp_path / "refdata.json")
    doc = json.loads(world.refdata.read_text())
    doc["instruments"] = [i for i in doc["instruments"] if i["id"] != 29]
    few.refdata.write_text(json.dumps(doc))
    with pytest.raises(SystemExit, match="1 个币没法用(.|\n)*编号 29"):
        batch.main(few, None, tmp_path / "x.md")


def test_removing_the_market_leaves_the_rest():
    rng = np.random.default_rng(1)
    market, own = rng.normal(0.001, 0.03, 4000), rng.normal(0.001, 0.01, 4000)
    beta, rest = batch.without_market(0.4 * market + own, market)
    assert beta == pytest.approx(0.4, abs=0.02) and rest == pytest.approx(ev.sharpe(own), abs=0.05)


@needs_engine
@needs_db
def test_a_fixed_strategy_cannot_probe_when_a_coin_was_listed(world, tmp_path):
    """真的回测程序加 MCP 服务：名单里的币用在普通策略里，报错里没有任何日期，也没有币名。"""
    ids = {i["symbol"]: i["id"] for i in json.loads(world.refdata.read_text())["instruments"]}
    cfg = replace(world, pool=frozenset(ids), instruments={"binance_um": ids}, runs_dir=tmp_path,
                  build=lambda s: grade.compiled(s), wait_s=60)  # fmt: skip
    server = create_server(cfg)

    async def ask(source):
        async with Client(server) as c:
            row = (await c.call_tool("submit_candidate", {"source": source})).structured_content
            args = {"candidate_id": row["id"], "date_from": "2024-01-01", "date_to": "2025-03-01"}
            return (await c.call_tool("start_backtest", args)).structured_content

    fixed = re.sub(r"(rolling_members\(&self\) -> bool \{\s*)true", r"\1false", SOURCES["mom-7"])
    job = asyncio.run(ask(fixed))
    assert job["status"] == "failed" and "rolling_members" in job["error"]
    assert not re.search(r"20\d\d|C\d\dUSDT", job["error"])
    job = asyncio.run(ask(SOURCES["mom-7"]))
    assert job["status"] == "done" and "rolling" in job["result"]


@needs_engine
def test_the_skill_example_for_many_coins_runs(data, tmp_path):
    text = (grade.REPO / "agent/skills/strategy-research/SKILL.md").read_text()
    source = text.split("```rs\n")[1].split("```")[0]
    assert params.loose_numbers(source) == [] and batch.pool_ids(source) == IDS[:14]
    built = grade.compiled(source)
    assert built.wasm, built.detail
    cfg = Config("", LOCKBOX, data_dir=data, refdata=data.parent / "refdata.json")
    run = ev.backtest(cfg, built.wasm, *ev.train_range(cfg))
    assert run.result["trading"]["maker_fills"] > 50 and ev.stuck(run.result) == ""
