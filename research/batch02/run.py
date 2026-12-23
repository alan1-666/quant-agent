"""第二批策略跑一遍：编译、打分、前两道门，写出结果表。不开锁箱。

    python -m research.batch02.run        # 表打在屏幕上，也写进 runs/batch-02.md

要先有行情（python -m research.data.binance universe）和编好的回测程序。
重跑是安全的：同样的引擎、数据和规则下，过门的结果直接取库里的。
"""

import json
import re
import sys
from pathlib import Path

import numpy as np

from research.gates import evaluate as ev
from research.gates import gates
from research.mcp_server.server import DAY_NS, REPO, Config
from research.registry import store

HERE = Path(__file__).parent
MARKET = (1, 2)  # 大盘：BTC、ETH 各半，每天调回
HEAD = (
    "| 策略 | 总收益 | 夏普 | 最大回撤 | 分数 | 一年换手 | 去掉大盘后的夏普 | beta | 停在 | 原因 |"
)


def pool_ids(source: str) -> list[int]:
    body = re.search(r"const POOL: \[InstrumentId; (\d+)\] = \[([^\]]*)\];", source)
    return [int(x) for x in body[2].split(",") if x.strip()]


def missing(cfg: Config, ids: set[int]) -> list[str]:
    """名单里没有品种信息或没有行情的。缺一个都不跑：悄悄少几个币，跑的就不是登记的规则了。"""
    info = {i["id"]: i for i in json.loads(cfg.refdata.read_text())["instruments"]}
    out = []
    for i in sorted(ids):
        ref = info.get(i)
        if ref is None:
            out.append(f"编号 {i}：refdata.json 里没有")
        elif not (cfg.data_dir / ref["venue"] / ref["symbol"] / "bars/meta.json").exists():
            out.append(f"{ref['symbol']}：没有行情")
    return out


def market_daily(cfg: Config, end_ns: int, days: int) -> np.ndarray:
    info = {i["id"]: i for i in json.loads(cfg.refdata.read_text())["instruments"]}
    at = end_ns - np.arange(days, -1, -1) * DAY_NS
    out = np.zeros(days)
    for i in MARKET:
        bars = cfg.data_dir / info[i]["venue"] / info[i]["symbol"] / "bars"
        t = np.memmap(bars / "open_time_ns.bin", dtype="<i8", mode="r")
        close = np.memmap(bars / "close.bin", dtype="<i8", mode="r")
        price = close[np.maximum(np.searchsorted(t, at) - 1, 0)].astype(float)
        out += (price[1:] / price[:-1] - 1) / len(MARKET)
    return out


def without_market(daily: np.ndarray, market: np.ndarray) -> tuple[float, float]:
    """（beta，去掉 beta × 大盘以后的夏普）。"""
    beta = float(np.cov(daily, market)[0, 1] / market.var(ddof=1))
    return beta, ev.sharpe(daily - beta * market)


def row(cfg: Config, conn, name: str, source: str) -> str:
    cand = store.submit(conn, source, {"via": "batch-02", "name": name}, build=cfg.build)
    if cand["status"] != "built":
        raise RuntimeError(f"{name} 编译不过：{cand['reject_detail']}")
    last = gates.run_gates(cfg, conn, cand["id"], last_gate=2)[-1]
    stop = "两道都过了" if last["passed"] else f"门 {last['gate']}"
    why = "；".join(last["detail"]["failures"]).replace("|", "/").replace("\n", " ")
    try:
        run = ev.backtest(cfg, store.wasm(conn, cand["id"]), *ev.train_range(cfg))
    except ev.StrategyFailed:
        return f"| {name} | | | | 0 分 | | | | {stop} | {why} |"
    graded = ev.grade_run(run, source, ev.rules())
    score = "0 分" if graded.raw is None else f"{graded.raw:.2f}"
    beta, rest = without_market(run.daily, market_daily(cfg, run.end_ns, len(run.daily)))
    m, t = run.result["metrics"], run.result["trading"]
    return (
        f"| {name} | {run.total:.0%} | {run.sharpe:.2f} | {m['max_drawdown']:.0%} | {score} "
        f"| {t['turnover_per_year']:.0f} 倍 | {rest:.2f} | {beta:.2f} | {stop} | {why} |"
    )


def main(cfg: Config | None = None, only: list[str] | None = None, out: Path = REPO / "runs/batch-02.md") -> str:  # fmt: skip
    cfg = cfg or Config.from_env()
    sources = {p.stem: p.read_text() for p in sorted(HERE.glob("*.rs"))}
    sources = {n: s for n, s in sources.items() if not only or n in only}
    if gone := missing(cfg, {i for s in sources.values() for i in pool_ids(s)} | set(MARKET)):
        sys.exit(f"名单里有 {len(gone)} 个币没法用，没有开始跑：\n  " + "\n  ".join(gone))
    start, end = ev.train_range(cfg)
    lines = [
        f"训练段 {start} 到 {end}（不含），成本已扣，锁箱没有打开。",
        "",
        HEAD,
        "|" + "---|" * 10,
    ]
    with store.connect(cfg.database_url) as conn:
        store.init_schema(conn)
        for i, (name, source) in enumerate(sources.items(), 1):
            print(f"[{i}/{len(sources)}] {name}", file=sys.stderr, flush=True)
            lines.append(row(cfg, conn, name, source))
    text = "\n".join(lines) + "\n"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(text)
    print(text)
    return text


if __name__ == "__main__":
    main()
