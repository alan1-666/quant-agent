"""对齐测试。每条差异打一行 JSON，最后一行是汇总。

    python -m research.align bars    --day 2026-12-20 --instrument 1 录制文件…
    python -m research.align targets --replay runs/replay [--day 2026-12-20] core输入日志…
    python -m research.align fills   --day 2026-12-20 --account 1 --strategy 3 --backtest runs/x

文件按时间先后给。退出码：0 一致，1 不一致，2 没法比（缺数据、缺配置、文件损坏）。

bars     一天的最后一根线在第二天零点才收盘，所以录制文件要多给第二天零点那个小时的。
         币安当月还没有官方月度文件，先跑 python -m research.align.fetch 按天取。
targets  先跑 backtest --replay <策略输入日志> --strategy x.wasm --out runs/replay。
         成员会变的策略还要带 --refdata，给交易进程当时用的那份。
fills    回测要从模拟盘开始之前、够预热的那天跑起，资金和杠杆配成和模拟盘一样，一直跑到这一天结束。
         当月的行情同样先用 research.align.fetch 取。Hyperliquid 录满之前的日子行情是借来的，不给比。
"""

import argparse
import json
import sys
import traceback
from datetime import UTC, date, datetime
from pathlib import Path

import numpy as np

from research.align import compare, load
from research.registry import store


def run(argv: list[str] | None) -> compare.Report:
    p = argparse.ArgumentParser(
        prog="research.align", description=__doc__, formatter_class=argparse.RawTextHelpFormatter
    )
    sub = p.add_subparsers(dest="check", required=True)
    bars, targets, fills = (sub.add_parser(n) for n in ("bars", "targets", "fills"))
    for s in (bars, fills):
        s.add_argument("--day", type=date.fromisoformat, required=True, help="UTC 日期")
        s.add_argument("--root", type=Path, default=Path("data"))
    bars.add_argument("--instrument", type=int, required=True)
    bars.add_argument("files", type=Path, nargs="+")
    targets.add_argument("--replay", type=Path, required=True)
    targets.add_argument("--day", type=date.fromisoformat, help="不给就比整份日志")
    targets.add_argument("files", type=Path, nargs="+")
    fills.add_argument("--account", type=int, required=True)
    fills.add_argument("--strategy", type=int, required=True)
    fills.add_argument("--mode", choices=("paper", "live"), default="paper")
    fills.add_argument("--backtest", type=Path, required=True)
    fills.add_argument("--config", type=Path, default=compare.REPO / "config/research.json")
    a = p.parse_args(argv)

    window = load.day_range(a.day) if a.day else ()
    if a.check == "targets":
        calls, rows, strategy_id = load.replayed(a.replay)
        core = load.messages(a.files, "TargetWeight")
        if core is None:
            core = np.empty(0, load.TARGET_WEIGHT)
        return compare.compare_targets(calls, rows, core, strategy_id, *window)
    known = load.instruments(a.root / "refdata.json")
    if a.check == "bars":
        if a.instrument not in known:
            raise compare.AlignError(f"refdata 里没有品种 {a.instrument}")
        lake = load.lake_bars(a.root, known[a.instrument], a.day)
        recorded = load.messages(a.files, "Kline")
        if recorded is None or len(recorded) == 0:
            raise compare.AlignError("录制文件里一根 K 线都没有")
        return compare.compare_bars(recorded, lake, a.instrument, *window)
    rules = compare.load_rules(a.config)
    book, capital = load.backtest_book(a.backtest)
    with store.connect() as conn:
        live = load.live_book(conn, a.account, a.strategy, a.mode)
    return compare.compare_fills(live, book, known, capital, *window, rules)


def utc(ns: int) -> str:
    return datetime.fromtimestamp(ns // 1_000_000_000, UTC).strftime("%Y-%m-%d %H:%M:%S")


def main(argv: list[str] | None = None) -> int:
    try:
        report = run(argv)
    except Exception:  # noqa: BLE001 没比成和比出不一致要分得开：不拦的话 Python 的退出码也是 1
        traceback.print_exc()
        return 2
    for d in report.diffs:
        at = next(d[k] for k in ("open_time_ns", "bar_close_ns", "ts_ns") if k in d)
        print(json.dumps({"utc": utc(at), **d}, ensure_ascii=False))
    tail = {"check": report.check, "ok": report.ok, "summary": report.summary, "breaches": report.breaches}  # fmt: skip
    print(json.dumps(tail, ensure_ascii=False))
    return 0 if report.ok else 1


if __name__ == "__main__":
    sys.exit(main())
