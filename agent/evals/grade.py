"""给策略代码判分：在同一段行情上，把候选每一刻的目标仓位和参考策略的相比。

比目标仓位，不比成交和收益：收益相近的两个策略可能完全不是一回事。
"""

import atexit
import shutil
import subprocess
import tempfile
import tomllib
from dataclasses import dataclass
from functools import lru_cache
from pathlib import Path

import numpy as np

from research.data import colfile
from research.registry import build

REPO = Path(__file__).resolve().parents[2]
BACKTEST = REPO / "build/release/apps/backtest/backtest"
DATA = REPO / "data/col"
REFDATA = REPO / "data/refdata.json"
FROM, TO = "2024-01-01", "2026-06-01"  # 到锁箱为止
# 想法的规则写全了，正确实现的重合度就是 1。0.995 能拦下「晚一根」和「回看差一根」，实测见 docs/notes/evals.md。
PASS_OVERLAP = 0.995
COMPARE_FROM = "2024-08-01"  # 前面留给各策略攒 K 线，回看根数留多留少不影响得分
# 把历史整体往后挪整 52 周再跑一遍。按星期、小时做的策略不受影响，靠背历史日期的策略会变样。
SHIFT_NS = 52 * 7 * 86_400_000_000_000

SOURCE = """\
use quant_sdk::{{math, Context, InstrumentId, Spec, Strategy, Targets}};

pub type Entry = Idea;

const BTC: InstrumentId = 1;
const ETH: InstrumentId = 2;

#[derive(Default)]
pub struct Idea {{ {state} }}

#[allow(unused)]
impl Strategy for Idea {{
    fn spec(&self) -> Spec {{
        Spec {{ instruments: vec!{ids}, bar_minutes: {minutes}, warmup_bars: {warmup} }}
    }}

    fn on_bar(&mut self, ctx: &Context, out: &mut Targets) {{
        let b = ctx.bars({first});
        let c: Vec<f64> = b.closes().collect();
        let e: Vec<f64> = ctx.bars({last}).closes().collect();
        {body}
    }}
}}
"""


def load_ideas() -> list[dict]:
    return tomllib.loads(Path(__file__).with_name("ideas.toml").read_text())["ideas"]


def reference_source(idea: dict) -> str:
    return SOURCE.format(
        state=idea.get("state", ""), ids=idea["ids"], minutes=idea["minutes"], warmup=idea["warmup"],
        first=idea["ids"][0], last=idea["ids"][-1], body=idea["body"].strip(),
    )  # fmt: skip


@lru_cache(maxsize=256)
def compiled(source: str) -> build.Result:
    return build.build(source)


@dataclass(frozen=True)
class Targets:
    """每个品种的目标仓位，阶梯函数：从 ts[i] 起是 weight[i]，之前是 0。"""

    steps: dict[int, tuple[np.ndarray, np.ndarray]]
    start: int
    end: int

    def at(self, instrument: int, times: np.ndarray) -> np.ndarray:
        if instrument not in self.steps:
            return np.zeros(len(times))
        ts, weight = self.steps[instrument]
        i = np.searchsorted(ts, times, side="right") - 1
        return np.where(i >= 0, weight[np.maximum(i, 0)], 0.0)


def _utc(date: str, shift_ns: int) -> str:
    return str((np.datetime64(date, "ns") + np.timedelta64(shift_ns, "ns")).astype("datetime64[D]"))


def run_targets(wasm: bytes, data: Path = DATA, shift_ns: int = 0) -> Targets:
    """跑一遍回测，取目标仓位。策略跑不完就抛 ValueError。"""
    with tempfile.TemporaryDirectory() as tmp:
        module = Path(tmp) / "strategy.wasm"
        module.write_bytes(wasm)
        p = subprocess.run(
            [BACKTEST, "--strategy", module, "--data", data, "--refdata", REFDATA, "--out", tmp,
             "--from", _utc(FROM, shift_ns), "--to", _utc(TO, shift_ns)],
            capture_output=True, text=True, timeout=300,
        )  # fmt: skip
        if p.returncode not in (0, 3):  # 3 是有单被风控拦下，目标仓位仍然有效
            raise ValueError(p.stderr.strip()[-500:])
        t = colfile.read_dataset(Path(tmp) / "targets")
        clock = colfile.read_dataset(Path(tmp) / "equity")["time_ns"]
    ids = t["instrument_id"]
    steps = {
        int(i): (t["ts_ns"][ids == i] - shift_ns, t["weight"][ids == i]) for i in np.unique(ids)
    }
    return Targets(steps, int(clock[0]) - shift_ns, int(clock[-1]) - shift_ns)


def overlap(a: Targets, b: Targets) -> float:
    """1 − 两边仓位之差的总量 ÷ 两边仓位的总量，按时间加权。

    完全一样是 1，一个空仓或方向相反是 0，仓位只有一半大是 0.67。
    没用相关系数：它看不出仓位大小不对，而且一直满仓的策略算不出相关。
    """
    lo, hi = int(np.datetime64(COMPARE_FROM, "ns").astype("i8")), max(a.end, b.end)
    lo = max(lo, min(a.start, b.start))
    diff = total = 0.0
    for i in a.steps.keys() | b.steps.keys():
        times = [s.steps[i][0] for s in (a, b) if i in s.steps]
        edges = np.unique(np.clip(np.concatenate([[lo], *times, [hi]]), lo, hi))
        held = np.diff(edges).astype(float)
        x, y = a.at(i, edges[:-1]), b.at(i, edges[:-1])
        diff += float((np.abs(x - y) * held).sum())
        total += float(((np.abs(x) + np.abs(y)) * held).sum())
    return 1.0 - diff / total if total else 1.0


@lru_cache(maxsize=1)
def shifted_data() -> Path:
    """只含币安两个品种的一份数据，时间整体后移 SHIFT_NS。"""
    root = Path(tempfile.mkdtemp(prefix="quant-shifted-"))
    atexit.register(shutil.rmtree, root, ignore_errors=True)  # 一份约 330 MB
    for symbol in ("BTCUSDT", "ETHUSDT"):
        for kind, column in (("bars", "open_time_ns"), ("funding", "funding_time_ns")):
            d = colfile.read_dataset(DATA / "binance_um" / symbol / kind)
            colfile.write_dataset(
                root / "binance_um" / symbol / kind, {**d, column: d[column] + SHIFT_NS}
            )
    return root


@lru_cache(maxsize=64)
def reference_targets(idea_id: str) -> Targets:
    idea = next(i for i in load_ideas() if i["id"] == idea_id)
    r = compiled(reference_source(idea))
    if r.wasm is None:
        raise RuntimeError(f"参考策略 {idea_id} 编译不过：{r.detail}")
    return run_targets(r.wasm)


def grade(idea_id: str, wasm: bytes) -> tuple[bool, str]:
    """返回（通过没有，原因）。"""
    try:
        got = run_targets(wasm)
        score = overlap(got, reference_targets(idea_id))
        if score < PASS_OVERLAP:
            return False, f"仓位和参考策略的重合度只有 {score:.3f}"
        moved = overlap(got, run_targets(wasm, shifted_data(), SHIFT_NS))
    except ValueError as e:
        return False, f"回测跑不完：{e}"
    if moved < 1.0 - 1e-9:
        return False, f"日期平移 52 周后仓位变了（重合度 {moved:.3f}），策略里写死了日期"
    return True, f"重合度 {score:.3f}"
