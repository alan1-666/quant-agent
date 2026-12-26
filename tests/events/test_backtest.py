"""分红和拆股在回测里的账，用 Python 另算一遍，和回测程序逐分钟核对。

这里只看四样东西：成交明细、交易所的分钟线、交易所的结算记录、分红拆股表。两处都故意换一种算法：
- 权益：不跟着时间走，用累计的成交直接算出每一分钟该有多少钱。
- 连续价格：回测从前往后乘，这里照雅虎后复权的办法从最后往前除。

ex_dates.json 是币安真实的 1 分钟线：EWY 2026-12-15 分红 16.08 美元（11.5%），闪迪 11-20 一拆八。
"""

import json
import shutil
import subprocess
from pathlib import Path

import numpy as np
import pytest

from research.data.colfile import read_dataset, write_dataset
from research.registry import build

REPO = Path(__file__).parents[2]
BACKTEST = REPO / "build/release/apps/backtest/backtest"
CASES = json.loads(Path(__file__).with_name("ex_dates.json").read_text())
MINUTE = 60_000_000_000
CAPITAL = 10_000 * 10**8
HOLD = """#![forbid(unsafe_code)]
//! 核账用：一直做多，不评价好坏。
use quant_sdk::{Context, InstrumentId, Spec, Strategy, Targets};
pub type Entry = Hold;
const ID: InstrumentId = 67;
#[derive(Default)]
pub struct Hold;
impl Strategy for Hold {
    fn spec(&self) -> Spec {
        Spec { instruments: vec![ID], bar_minutes: 1, warmup_bars: 1 }
    }
    fn on_bar(&mut self, _ctx: &Context, out: &mut Targets) {
        out.set(ID, 1.0);
    }
}
"""
# fmt: off
BAR = np.dtype([("id", "<u4"), ("flags", "<u4"), ("open_time_ns", "<i8"), ("open", "<f8"), ("high", "<f8"), ("low", "<f8"), ("close", "<f8"),
                ("volume", "<f8"), ("funding_rate", "<f8"), ("position_weight", "<f8"), ("action_ns", "<i8"), ("action_ratio", "<f8")])
RECORD = np.dtype([("size", "<u4"), ("check", "<u4"), ("now_ns", "<i8"), ("n_bars", "<u4"), ("reserved", "<u4"), ("bar", BAR), ("chain", "V8")])
# fmt: on

pytestmark = pytest.mark.skipif(
    not BACKTEST.exists() or not shutil.which("cargo"), reason="没有编好的回测程序或 cargo"
)


class Run:
    """跑一次策略，不给就是「一直拿满仓」。读回结果和它看到的每一根线。"""

    def __init__(self, out: Path, data: Path, refdata: Path, symbol: str, source: str = HOLD):
        doc = json.loads(refdata.read_text())["instruments"]
        self.info = next(i for i in doc if i["symbol"] == symbol)
        made = build.build(source.replace("= 67;", f"= {self.info['id']};"))
        assert made.wasm, (made.reject_kind, made.detail)
        (out / "s.wasm").write_bytes(made.wasm)
        cmd = [BACKTEST, "--strategy", out / "s.wasm", "--data", data, "--refdata", refdata,
               "--out", out / "run", "--input-log", out / "input.log"]  # fmt: skip
        p = subprocess.run(cmd, capture_output=True, text=True)
        assert p.returncode == 0, p.stderr
        self.result = json.loads((out / "run/result.json").read_text())
        self.fills = read_dataset(out / "run/fills")
        self.equity = read_dataset(out / "run/equity")
        root = data / "binance_um" / symbol
        self.bars, self.funding = read_dataset(root / "bars"), read_dataset(root / "funding")
        log = (out / "input.log").read_bytes()[56 + 16 :]  # 文件头，和第一条「重启标记」
        self.seen = np.frombuffer(log, RECORD)["bar"]
        table = json.loads(refdata.with_name("corp_actions.json").read_text())["actions"]
        last = self.bars["open_time_ns"][-1]
        self.actions = [
            a for a in table if a["symbol"] == symbol and price_ns(a) <= last
            and a["venue"] == "binance_um" and price_ns(a) > self.bars["open_time_ns"][0]
        ]  # fmt: skip


def price_ns(action: dict) -> int:
    """从哪一分钟起，成交价是分红或拆股以后的。"""
    return action["resume_ns" if action["kind"] == "split" else "effective_ns"]


def first_trade(bars: dict, at: int) -> int:
    """at 起第一根有成交的线是第几根。在它之前，最近的成交价还是老的。"""
    return int(np.flatnonzero((bars["open_time_ns"] >= at) & (bars["volume"] > 0))[0])


def recount(run: Run) -> np.ndarray:
    """每一分钟结束时的权益，10^-8 美元。"""
    t = run.bars["open_time_ns"] + MINUTE
    unit = 10 ** (8 - run.info["price_exp"] - run.info["qty_exp"])
    f = run.fills
    signed = f["side"] * f["qty"]
    # 吃单成交在下一分钟的开头，挂单成交在这一分钟的末尾，时间戳却可能一样
    when = f["ts_ns"] + (1 - f["is_maker"])
    held = np.r_[0, np.cumsum(signed)]
    spent = np.r_[0, np.cumsum(signed * f["price"] * unit + f["fee"])]
    n = np.searchsorted(when, t, side="right")
    equity = CAPITAL - spent[n] + held[n] * run.bars["close"] * unit
    equity = equity.astype("f8")
    g = run.funding
    special = g.get("special", np.zeros(len(g["rate"]), "i8"))
    for ns, rate, mark, dividend in zip(
        g["funding_time_ns"], g["rate"], g["price"], special, strict=True
    ):
        if not t[0] - MINUTE <= ns <= t[-1]:
            continue
        qty = held[np.searchsorted(when, ns, side="right")]
        # 平常的资金费在结算那一分钟记，分红等价格跌下来的那一分钟记
        start = first_trade(run.bars, ns) if dividend else np.searchsorted(t, ns)
        equity[start:] -= float(qty * mark * unit) * float(rate) / 1e8
    return equity


def continuous(run: Run) -> dict[str, np.ndarray]:
    """后复权：每件事之前的价格，分红乘 1 − D/P，拆股除以比例。最后整个换成以第一根为准，和策略看到的一样。"""
    b = run.bars
    price, shares = np.ones(len(b["close"])), np.ones(len(b["close"]))
    mixed = []  # 除息那一分钟里先后有两种价格
    for a in run.actions:
        i, v = first_trade(b, price_ns(a)), a["versions"]
        if a["kind"] == "split":
            ratio = v[-1]["shares_new"] / v[-1]["shares_old"]
            price[:i] /= ratio
            shares[:i] *= ratio
            continue
        known = [x for x in v if x["known_ns"] <= a["effective_ns"]] or v[:1]
        amount, p = float(known[-1]["amount"]), b["close"][i - 1] / 10 ** run.info["price_exp"]
        if b["open_time_ns"][i] == price_ns(a):
            mixed.append((i, p - amount / 2))
        price[:i] *= 1 - amount / p
    price, shares = price / price[0], shares / shares[0]
    out = {k: b[k] / 10 ** run.info["price_exp"] * price for k in ("open", "high", "low", "close")}
    for i, middle in mixed:
        for k in ("open", "high", "low"):
            raw = b[k][i] / 10 ** run.info["price_exp"]
            out[k][i] = raw * price[i - 1 if raw > middle else i]
    four = np.stack(list(out.values()))
    return out | {"high": four.max(0), "low": four.min(0), "volume": b["volume"] * shares}


def check(run: Run) -> None:
    assert len(run.fills["qty"]) > 0
    np.testing.assert_array_equal(run.equity["time_ns"], run.bars["open_time_ns"] + MINUTE)
    assert np.abs(run.equity["equity"] - recount(run)).max() < 100  # 百万分之一美元
    assert len(run.seen) == len(run.bars["close"])
    for k, x in continuous(run).items():
        np.testing.assert_allclose(run.seen[k], x, rtol=1e-9, err_msg=k)


@pytest.fixture
def case(tmp_path):
    def make(symbol: str, quiet: int = 0, source: str = HOLD, listed: bool = True) -> Run:
        """quiet：除息以后的头几分钟改成没有成交，价格停在除息前。listed：分红拆股表里有没有这件事。"""
        c = CASES[symbol]
        root = tmp_path / "col/binance_um" / symbol
        n = len(c["bars"]["close"])
        bars = {"open_time_ns": c["from_ns"] + MINUTE * np.arange(n)}
        ex = int(np.searchsorted(bars["open_time_ns"], c["action"]["effective_ns"]))
        for k in ("open", "high", "low", "close"):
            bars[k] = np.array(c["bars"][k], "i8")
            bars[k][ex : ex + quiet] = c["bars"]["close"][ex - 1]
        bars["volume"] = np.array(c["bars"]["volume"], "f8")
        bars["volume"][ex : ex + quiet] = 0
        write_dataset(root / "bars", bars)
        write_dataset(root / "funding", {k: np.array(v, "i8") for k, v in c["funding"].items()})
        refdata = tmp_path / "refdata.json"
        refdata.write_text(json.dumps({"instruments": [c["instrument"]]}))
        through = int(bars["open_time_ns"][-1]) + MINUTE
        table = {"through_ns": through, "actions": [c["action"]] if listed else []}
        refdata.with_name("corp_actions.json").write_text(json.dumps(table))
        return Run(tmp_path, tmp_path / "col", refdata, symbol, source)

    return make


def test_the_dividend_is_real_money_and_not_a_crash(case):
    run = case("EWYUSDT")
    check(run)
    assert run.result["corp_actions"]["EWYUSDT"] | {"cash": 0} == {
        "dividends": 1, "settled": 1, "cash": 0, "splits": 0, "close_outs": 0,
    }  # fmt: skip
    ex = first_trade(run.bars, price_ns(run.actions[0]))
    raw = run.bars["close"][ex] / run.bars["close"][ex - 1] - 1
    seen = run.seen["close"][ex] / run.seen["close"][ex - 1] - 1
    assert raw < -0.10 and 0.01 < seen < 0.02  # 成交价跌了一成，算上分红其实是涨的
    f = run.fills
    held = (f["side"] * f["qty"])[f["ts_ns"] < price_ns(run.actions[0])].sum() / 100
    cash = float(run.result["corp_actions"]["EWYUSDT"]["cash"])
    assert cash == pytest.approx(held * 16.0816, rel=1e-6)
    # 差不多满仓：这一分钟权益涨了多少，和策略看到的涨幅一样
    step = run.equity["equity"][ex] / run.equity["equity"][ex - 1] - 1
    assert step == pytest.approx(seen, abs=0.003)


def test_the_dividend_waits_for_the_price_to_move(case):
    """冷门合约除息后几分钟没有成交，价格还是老的。分红先入账的话，权益会凭空高出一成再掉回来。"""
    run = case("EWYUSDT", quiet=5)
    check(run)
    assert run.result["corp_actions"]["EWYUSDT"]["settled"] == 1
    assert np.abs(np.diff(run.equity["equity"]) / CAPITAL).max() < 0.03


def leaves_at_the_ex_moment(side: str) -> str:
    ex = CASES["EWYUSDT"]["action"]["effective_ns"]
    leave = f"out.set(ID, if ctx.now_ns() < {ex} {{ {side} }} else {{ 0.0 }});"
    return HOLD.replace("_ctx", "ctx").replace("out.set(ID, 1.0);", leave)


@pytest.mark.parametrize("quiet", [0, 5])
@pytest.mark.parametrize("side", ["1.0", "-1.0"])
def test_leaving_at_the_ex_moment_is_not_a_free_lunch(case, side, quiet):
    """除息那一刻平仓：分红已经结完，最近的成交价还是老的。按老价成交，平多白赚一成，平空白亏一成。"""
    run = case("EWYUSDT", quiet, leaves_at_the_ex_moment(side))
    check(run)
    assert run.fills["ts_ns"][-1] > price_ns(run.actions[0])
    assert (run.fills["side"] * run.fills["qty"]).sum() == 0
    assert abs(run.result["metrics"]["total_return"]) < 0.03


def test_a_settlement_the_table_does_not_know_goes_to_whoever_held_it(case):
    """币安结过几次查不到来由的分红（RKLB）。表里没有，也就不会停下不交易：结算以后马上平仓的，钱照样归它。"""
    run = case("EWYUSDT", source=leaves_at_the_ex_moment("1.0"), listed=False)
    check(run)
    n = run.result["corp_actions"]["EWYUSDT"]
    assert (n["dividends"], n["settled"]) == (0, 1) and float(n["cash"]) > 1000


def test_the_split_is_not_a_loss(case):
    run = case("SNDKUSDT")
    check(run)
    n = run.result["corp_actions"]["SNDKUSDT"]
    assert (n["splits"], n["close_outs"], n["dividends"]) == (1, 0, 0)
    a = run.actions[0]
    halt, resume = a["effective_ns"], a["resume_ns"]
    assert run.bars["close"].max() / run.bars["close"].min() > 8
    assert np.abs(np.diff(np.log(run.seen["close"]))).max() < 0.05
    # 停盘前 2 小时到恢复后 1 小时没有仓位，权益一分不动
    hour = 60 * MINUTE
    t = run.equity["time_ns"]
    quiet = run.equity["equity"][(t > halt - hour) & (t <= resume + hour)]
    assert len(quiet) > 200 and quiet.min() == quiet.max()
    ts = run.fills["ts_ns"]
    assert (ts < halt - hour).any() and (ts >= resume + hour).any()
    assert not ((ts >= halt - hour) & (ts < resume + hour)).any()


@pytest.mark.skipif(not (REPO / "data/col/binance_um/SNDKUSDT").exists(), reason="没有真实行情")
@pytest.mark.parametrize("symbol", ["SNDKUSDT", "SPYUSDT", "QQQUSDT", "XLEUSDT"])
def test_months_of_real_prices(tmp_path, symbol):
    run = Run(tmp_path, REPO / "data/col", REPO / "data/refdata.json", symbol)
    check(run)
    done = run.result["corp_actions"][symbol]
    kinds = [a["kind"] for a in run.actions]
    assert done["splits"] == kinds.count("split")
    assert done["settled"] == int(run.funding.get("special", np.zeros(1)).sum())
