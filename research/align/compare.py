"""对齐测试的三项比对（架构文档 §7.3）。这里只有计算，读文件和读库在 load.py。

compare_bars     行情一致：录制的已收盘 1 分钟线对数据湖，逐条、逐字段相等
compare_targets  策略一致：重放出来的目标仓位对 core 输入日志，权重按位相等
compare_fills    成交偏差：模拟盘对同期回测，偏差在阈值内。晋级门 5 也调它

三个函数都返回 Report。数据本身不能比（是空的、缺一段、字段不对）时抛 AlignError，不算「不一致」。
价格、数量、金额全程是整数，只有最后的比率是浮点。
"""

import json
from collections import defaultdict
from dataclasses import asdict, dataclass, field
from functools import cache
from itertools import zip_longest
from pathlib import Path

import numpy as np

REPO = Path(__file__).resolve().parents[2]
MINUTE_NS = 60_000_000_000
DAY_NS = 86_400_000_000_000
ZEROS = (0, 1 << 63)  # 0.0 和 -0.0 的位模式
BAR_FIELDS = ("open", "high", "low", "close", "volume")
RULES = ("match_minutes", "max_unmatched", "max_price_bp", "max_position_gap", "max_fee_bp", "max_return_bp")  # fmt: skip


class AlignError(Exception):
    """没法比：缺数据、缺配置，或者两边的东西对不上号。"""


@dataclass(frozen=True)
class Report:
    check: str
    ok: bool
    summary: dict
    diffs: list[dict] = field(default_factory=list)  # 逐条清单
    breaches: list[dict] = field(default_factory=list)  # 只有成交偏差用：哪几个指标超了阈值

    def as_dict(self) -> dict:
        return asdict(self)


# ---- 1. 行情一致 ----


def compare_bars(recorded, lake, instrument_id: int, start_ns: int, end_ns: int) -> Report:
    """recorded：录制里的 Kline（numpy 结构化数组或 polars 表），可以混着别的品种和别的时间。
    lake：同一个品种的标准数据，列是 open_time_ns 加 BAR_FIELDS，价格和数量已经是同一精度的整数。
    范围按开盘时间算，含 start_ns、不含 end_ns，必须一分钟不缺，否则它没资格当标准。
    """
    truth = _by_minute(lake, start_ns, end_ns)
    if len(truth) != (end_ns - start_ns) // MINUTE_NS:
        raise AlignError(
            f"数据湖这一段应有 {(end_ns - start_ns) // MINUTE_NS} 根，实际 {len(truth)} 根"
        )

    ids, times = np.asarray(recorded["instrument_id"]), np.asarray(recorded["open_time_ns"])
    keep = np.flatnonzero((ids == instrument_id) & (times >= start_ns) & (times < end_ns))
    columns = [np.asarray(recorded[f])[keep].tolist() for f in BAR_FIELDS]
    backfill = np.asarray(recorded["backfill"])[keep].tolist()

    diffs, seen, newest = [], set(), start_ns - 1
    for t, late, *got in zip(times[keep].tolist(), backfill, *columns, strict=True):
        at = {"open_time_ns": t, "backfill": late}
        if t in seen:
            diffs.append({"kind": "duplicate", **at})
            continue
        if t < newest:
            diffs.append({"kind": "out_of_order", **at, "after_ns": newest})
        seen.add(t)
        newest = max(newest, t)
        if t not in truth:
            diffs.append({"kind": "not_in_lake", **at})
            continue
        for name, a, b in zip(BAR_FIELDS, got, truth[t], strict=True):
            if a != b:
                diffs.append({"kind": "value", **at, "field": name, "recorded": a, "lake": b})
    diffs += [{"kind": "not_recorded", "open_time_ns": t} for t in truth if t not in seen]
    diffs.sort(key=lambda d: d["open_time_ns"])
    summary = {"instrument_id": instrument_id, "lake": len(truth), "recorded": len(keep),
               "backfilled": sum(1 for b in backfill if b), "kinds": _count(diffs)}  # fmt: skip
    return Report("bars", not diffs, summary, diffs)


def _by_minute(lake, start_ns: int, end_ns: int) -> dict[int, tuple]:
    times = np.asarray(lake["open_time_ns"])
    keep = (times >= start_ns) & (times < end_ns)
    rows = [np.asarray(lake[f])[keep] for f in BAR_FIELDS]
    if any(r.dtype.kind not in "iu" for r in rows):
        raise AlignError("数据湖的价格和数量要先转成整数再比")
    return dict(
        zip(times[keep].tolist(), zip(*(r.tolist() for r in rows), strict=True), strict=True)
    )


def _count(diffs: list[dict]) -> dict[str, int]:
    out: dict[str, int] = defaultdict(int)
    for d in diffs:
        out[d["kind"]] += 1
    return dict(out)


# ---- 2. 策略一致 ----


def compare_targets(
    calls, targets, core, strategy_id: int, start_ns: int = 0, end_ns: int = 2**63 - 1
) -> Report:
    """calls、targets：`backtest --replay` 写出的两份列文件。core：core 输入日志里的 TargetWeight。

    范围按 K 线收盘时刻算，不含 start_ns、含 end_ns：一天的最后一根线在第二天零点收盘。

    策略「沿用上次」时不发消息，所以重放输出为空的那一刻，core 里也必须什么都没有。
    同一时刻可能有几次输出（重启前后各一次），配对见 _align。

    calls 带着 members 的是成员会变的策略。重放是直接调模块，没有经过交易进程的加工，所以先把两边
    本来就会不一样的去掉，去完是空的就当没有输出：
      - 那一刻不在名单里的。重放那边全去掉：交易进程不管模块说多少，都按 0 算。core 那边只去掉 0：
        别的数说明名单没起作用，要报出来。
      - 重放那边，权重是 0、两边又都从来没给过仓位的品种。多半是配置里没列它，交易进程不发。
        只看 core 不行：昨天开的仓今天才平，今天的日志里可能就没有它，漏发的平仓会被当成没事。
    离开名单的那一刻要平仓的 0 是交易进程补的，重放里没有，所以单独查：core 从那一刻起第一次提到它
    必须是 0。
    """
    members = calls.get("members")
    own = core[core["strategy_id"] == strategy_id]
    traded = {*own["instrument_id"].tolist(), *targets["instrument_id"][targets["weight"] != 0].tolist()}  # fmt: skip

    def listed(t: int, instrument: int) -> bool:
        spans = members.get(instrument)
        return spans is None or any(a <= t and (b is None or t < b) for a, b in spans)

    def away(t: int, instrument: int) -> bool:
        return not (listed(t - MINUTE_NS, instrument) and listed(t, instrument))

    outputs: dict[int, list[dict]] = defaultdict(list)  # 收盘时刻 → 这一刻的非空输出
    silent: dict[int, str] = {}  # 有调用但没有输出的时刻，和原因
    formal: set[int] = set()  # 不是预热的调用
    n_calls = row = 0
    boots = calls["boot"].tolist()
    ids, bits = targets["instrument_id"].tolist(), _bits(targets["weight"])
    if targets["ts_ns"].tolist() != np.repeat(calls["ts_ns"], np.maximum(calls["n_targets"], 0)).tolist():  # fmt: skip
        raise AlignError("重放结果的 calls 和 targets 对不上，不是同一次重放写的")
    for i, (t, warmup, n) in enumerate(zip(calls["ts_ns"].tolist(), calls["warmup"].tolist(), calls["n_targets"].tolist(), strict=True)):  # fmt: skip
        first, row = row, row + max(n, 0)
        if not start_ns < t <= end_ns:
            continue
        if warmup:
            silent.setdefault(t, "预热，输出不算")
            continue
        n_calls += 1
        formal.add(t)
        legs = list(zip(ids[first:row], bits[first:row], strict=True))
        if members is not None:
            legs = [(k, w) for k, w in legs if not away(t, k) and (w not in ZEROS or k in traded)]
        if legs:
            # 进程在记下输入之后、发出目标之前死掉，这一次就只有重放有
            last = i + 1 < len(boots) and boots[i + 1] != boots[i]
            outputs[t].append({"legs": legs,
                               "boot": boots[i], "last_before_restart": last})  # fmt: skip
        else:
            silent[t] = "策略出错" if n < 0 else "输出为空，沿用上一次的目标"
    if n_calls == 0:
        raise AlignError("重放结果在这段时间里一次调用都没有")

    diffs = []
    sent = _core_outputs(core, strategy_id, start_ns, end_ns)
    if members is not None:
        for t, groups in sent.items():
            for g in groups:
                kept = [(k, w) for k, w in g["legs"] if not (w in ZEROS and away(t, k))]
                g["n"] -= len(g["legs"]) - len(kept)
                g["legs"] = kept
            sent[t] = [g for g in groups if g["n"]]
        for k, t in sorted((k, t) for k in traded & members.keys() for t in formal
                           if listed(t - MINUTE_NS, k) and not listed(t, k)):  # fmt: skip
            after = own["weight"][(own["instrument_id"] == k) & (own["bar_close_ns"] >= t)]
            if len(after) == 0 or after[0] != 0:
                diffs.append({"kind": "not_closed", "bar_close_ns": t, "instrument_id": k})
    for t in sorted(outputs.keys() | sent.keys()):
        mine, theirs = outputs.get(t, []), sent.get(t, [])
        for a, b in _align(mine, theirs):
            if b is None:
                diffs.append({"kind": "not_in_core", "bar_close_ns": t, "boot": a["boot"], "last_before_restart": a["last_before_restart"],
                              "replay": _show(a["legs"])})  # fmt: skip
            elif a is None:
                why = "同一刻的输出比重放的多" if mine else silent.get(t, "输入日志里没有这一刻")
                diffs.append({"kind": "not_in_replay", "bar_close_ns": t, "why": why, "core": _show(b["legs"])})  # fmt: skip
            else:
                diffs += _compare_output(t, a["legs"], b)
    summary = {"strategy_id": strategy_id, "calls": n_calls, "replay_outputs": sum(map(len, outputs.values())),
               "core_outputs": sum(map(len, sent.values())), "kinds": _count(diffs)}  # fmt: skip
    return Report("targets", not diffs, summary, diffs)


def _bits(weight) -> list[int]:
    return np.ascontiguousarray(weight, dtype="<f8").view("<u8").tolist()


def _core_outputs(core, strategy_id: int, start_ns: int, end_ns: int) -> dict[int, list[dict]]:
    """把拆开的 TargetWeight 拼回一次次输出。连续、同一时刻、序号从 0 接着数的才算同一次。"""
    mine = core[core["strategy_id"] == strategy_id]
    out: dict[int, list[dict]] = defaultdict(list)
    current = None
    rows = zip(mine["bar_close_ns"].tolist(), mine["index"].tolist(), mine["n"].tolist(), mine["instrument_id"].tolist(), _bits(mine["weight"]), strict=True)  # fmt: skip
    for t, index, n, instrument, bits in rows:
        if current is None or index == 0 or (current["t"], current["n"], len(current["legs"])) != (t, n, index):  # fmt: skip
            current = {"t": t, "n": n, "legs": []}
            if start_ns < t <= end_ns:
                out[t].append(current)
        current["legs"].append((instrument, bits))
    return out


def _align(mine: list[dict], theirs: list[dict]) -> list[tuple[dict | None, dict | None]]:
    """同一时刻两边的几次输出怎么配对，多出来的一边配 None。

    一次启动记下输入、还没发出目标就死了，下一次启动又处理同一根线，core 里就少一条，而且少的
    往往是前面那条。按出现顺序硬配会拿这次启动去比那次启动。所以保持先后顺序，选差得最少的配法；
    一样少就算最早的那条没发出来，因为同一刻只有最后一次启动后面没有重启。
    """

    @cache
    def best(i: int, j: int) -> tuple[int, tuple]:
        if i == len(mine) and j == len(theirs):
            return 0, ()
        more = (len(mine) - i) - (len(theirs) - j)
        ways = []
        if more > 0:
            cost, rest = best(i + 1, j)
            ways.append((cost, ((mine[i], None), *rest)))
        if more < 0:
            cost, rest = best(i, j + 1)
            ways.append((cost, ((None, theirs[j]), *rest)))
        if i < len(mine) and j < len(theirs):
            cost, rest = best(i + 1, j + 1)
            wrong = sum(p != q for p, q in zip_longest(mine[i]["legs"], theirs[j]["legs"]))
            ways.append((cost + wrong, ((mine[i], theirs[j]), *rest)))
        return min(ways, key=lambda w: w[0])

    return list(best(0, 0)[1])


def _show(legs: list[tuple[int, int]]) -> list[dict]:
    weights = np.array([b for _, b in legs], dtype="<u8").view("<f8").tolist()
    return [
        {"instrument_id": i, "weight": w, "bits": f"{b:016x}"}
        for (i, b), w in zip(legs, weights, strict=True)
    ]


def _compare_output(t: int, replay: list[tuple[int, int]], core: dict) -> list[dict]:
    legs = core["legs"]
    if len(legs) != core["n"]:
        return [{"kind": "incomplete", "bar_close_ns": t, "want": core["n"], "got": len(legs), "core": _show(legs), "replay": _show(replay)}]  # fmt: skip
    if len(legs) != len(replay):
        return [{"kind": "count", "bar_close_ns": t, "core": _show(legs), "replay": _show(replay)}]
    return [
        {"kind": "weight", "bar_close_ns": t, "index": i, "core": _show([b])[0], "replay": _show([a])[0]}
        for i, (a, b) in enumerate(zip(replay, legs, strict=True)) if a != b
    ]  # fmt: skip


# ---- 3. 成交偏差 ----


def load_rules(path: Path = REPO / "config/research.json") -> dict:
    rules = json.loads(path.read_text()).get("align", {})
    if missing := [k for k in RULES if k not in rules]:
        raise AlignError(f"{path.name} 的 align 里缺 {'、'.join(missing)}")
    return rules


@dataclass(frozen=True)
class Book:
    """一边（模拟盘或回测）从空仓开始的全部成交和权益。成交要从头给，窗口开始时的持仓靠它累加出来。

    fills  列 ts_ns、instrument_id、side（1 买、-1 卖）、price、qty（raw）、fee（10^-8）
    equity 列 ts_ns、equity（10^-8）
    price_proxy 只有回测有：策略用到的品种里，价格借自别家的，品种名 → 来源。不交易、只当信号的也在里面

    一笔成交要么已经算进同一时刻的那条权益，要么时间比它晚：按天切的时候，成交和权益才会切在同一处。
    """

    fills: dict[str, np.ndarray]
    equity: dict[str, np.ndarray]
    price_proxy: dict[str, str] = field(default_factory=dict)


@dataclass
class _Fill:
    ts_ns: int
    side: int
    price: int
    qty: int
    fee: int


def compare_fills(
    live: Book, backtest: Book, instruments: dict[int, dict], capital: int, start_ns: int, end_ns: int, rules: dict
) -> Report:  # fmt: skip
    """窗口不含 start_ns、含 end_ns：回测把 23:59 那根线上的挂单成交记在收盘的零点整，它属于前一天。
    零点的信号触发的主动成交属于后一天，回测原来也记在零点整，load.backtest_book 会把它往后挪开。

    instruments：品种编号 → refdata 里的那一条。capital：资金（10^-8），两边必须配成一样的。
    """
    if not start_ns < end_ns or capital <= 0:
        raise AlignError("时间范围或资金不合理")
    for info in instruments.values():
        if info.get("price_from") and info["symbol"] in backtest.price_proxy:
            _refuse_borrowed(info, start_ns, end_ns)
    match_ns = int(rules["match_minutes"] * MINUTE_NS)
    a, b = _by_instrument(live.fills, end_ns), _by_instrument(backtest.fills, end_ns)
    diffs: list[dict] = []
    totals = defaultdict(int)  # 金额都是整数 10^-8
    position_area = 0  # 持仓差的金额 × 纳秒
    for instrument in sorted(a.keys() | b.keys()):
        if instrument not in instruments:
            raise AlignError(f"refdata 里没有品种 {instrument}")
        info = instruments[instrument]
        spare = 8 - info["price_exp"] - info["qty_exp"]
        if spare < 0:
            raise AlignError(f"品种 {instrument} 的价格和数量精度加起来超过 8 位")
        unit = 10**spare  # price × qty × unit = 金额
        x, y = a.get(instrument, []), b.get(instrument, [])

        in_x, in_y = ([f for f in side if f.ts_ns > start_ns] for side in (x, y))
        totals["live_fills"] += len(in_x)
        totals["backtest_fills"] += len(in_y)
        totals["live_fee"] += sum(f.fee for f in in_x)
        totals["backtest_fee"] += sum(f.fee for f in in_y)
        totals["notional"] += unit * sum(f.price * f.qty for f in in_x + in_y)
        for side in (1, -1):
            pairs, alone_x, alone_y = _match([f for f in in_x if f.side == side], [f for f in in_y if f.side == side], match_ns)  # fmt: skip
            for p, q, qty in pairs:
                worse = side * (p.price - q.price)  # 正数：模拟盘买贵了或卖便宜了
                totals["price_gap"] += unit * abs(worse) * qty  # 一笔贵、一笔便宜不能互相抵消
                totals["worse"] += unit * worse * qty
                totals["matched"] += unit * q.price * qty
                gap_bp = worse / q.price * 1e4
                if abs(gap_bp) > rules["max_price_bp"]:
                    diffs.append({"kind": "price", "ts_ns": p.ts_ns, "backtest_ts_ns": q.ts_ns, "instrument_id": instrument, "side": side,
                                  "qty": qty, "live": p.price, "backtest": q.price, "worse_bp": gap_bp})  # fmt: skip
            for kind, alone in (("only_live", alone_x), ("only_backtest", alone_y)):
                for f, qty in alone:
                    totals["unmatched"] += unit * f.price * qty
                    diffs.append({"kind": kind, "ts_ns": f.ts_ns, "instrument_id": instrument, "side": side, "qty": qty, "price": f.price})  # fmt: skip

        area, runs = _position_gap(x, y, unit, start_ns, end_ns, int(rules["max_position_gap"] * capital))  # fmt: skip
        position_area += area
        # 比配对时限短的持仓差只是成交有先后，不列
        diffs += [{"kind": "position", "instrument_id": instrument, **r} for r in runs if r["to_ns"] - r["ts_ns"] > match_ns]  # fmt: skip

    gains = [_equity_at(s.equity, end_ns, name) - _equity_at(s.equity, start_ns, name) for s, name in ((live, "模拟盘"), (backtest, "回测"))]  # fmt: skip
    # 每个指标：值、阈值。全部取绝对值比：模拟盘比回测好太多，一样说明成交模型不对
    metrics = {
        "unmatched": (totals["unmatched"] / totals["notional"] if totals["notional"] else 0.0, "max_unmatched"),
        "price_bp": (totals["price_gap"] / totals["matched"] * 1e4 if totals["matched"] else 0.0, "max_price_bp"),
        "position_gap": (position_area / (capital * (end_ns - start_ns)), "max_position_gap"),
        "fee_bp": ((totals["live_fee"] - totals["backtest_fee"]) / capital * 1e4, "max_fee_bp"),
        "return_bp": ((gains[0] - gains[1]) / capital * 1e4, "max_return_bp"),
    }  # fmt: skip
    breaches = [{"metric": m, "value": v, "limit": rules[k]} for m, (v, k) in metrics.items() if abs(v) > rules[k]]  # fmt: skip
    summary = {
        "live_fills": totals["live_fills"], "backtest_fills": totals["backtest_fills"],
        **{m: v for m, (v, _) in metrics.items()},
        "worse_bp": totals["worse"] / totals["matched"] * 1e4 if totals["matched"] else 0.0,  # 带方向，正数是模拟盘更差
        "live_fee": totals["live_fee"], "backtest_fee": totals["backtest_fee"],
        "live_return": gains[0] / capital, "backtest_return": gains[1] / capital, "kinds": _count(diffs),
    }  # fmt: skip
    diffs.sort(key=lambda d: d["ts_ns"])
    return Report("fills", not breaches, summary, diffs, breaches)


def _refuse_borrowed(info: dict, start_ns: int, end_ns: int) -> None:
    """价格会借自别家的品种，比的这段时间必须全是自己录的。

    模拟盘看到的是这个场所自己的行情。借来的只差几个基点，五个阈值拦不住，比过了也说明不了什么。
    """
    name, since = f"{info['symbol']} 的行情", info.get("recorded_from_ns")
    if since is None:
        raise AlignError(f"{name}整份借自 {info['price_from']}，不是模拟盘看到的。先用 research.align.fetch 取自己录的，"
                         "再让回测读它写的那份（门 5 是把 QUANT_DATA_DIR 指过去）")  # fmt: skip
    if start_ns < since:
        raise AlignError(f"{name} {_day(since)} 起才是自己录的，之前借自 {info['price_from']}，比对却要从 {_day(start_ns)} 开始。"
                         f"最早 {_day(since + end_ns - start_ns)} 才能比")  # fmt: skip


def _day(ns: int) -> np.datetime64:
    return np.datetime64(ns, "ns").astype("datetime64[D]")


def _by_instrument(fills, end_ns: int) -> dict[int, list[_Fill]]:
    names = ("ts_ns", "side", "price", "qty", "fee")
    columns = {k: np.asarray(fills[k]) for k in (*names, "instrument_id")}
    if any(c.dtype.kind not in "iu" for c in columns.values()):
        raise AlignError("成交的各列都要是整数")
    if (np.abs(columns["side"]) != 1).any() or (columns["qty"] <= 0).any() or (columns["price"] <= 0).any():  # fmt: skip
        raise AlignError("成交里有不合理的方向、数量或价格")
    out: dict[int, list[_Fill]] = defaultdict(list)
    for i in np.argsort(columns["ts_ns"], kind="stable"):
        if columns["ts_ns"][i] <= end_ns:
            out[int(columns["instrument_id"][i])].append(
                _Fill(*(int(columns[k][i]) for k in names))
            )
    return dict(out)


def _match(x: list[_Fill], y: list[_Fill], within_ns: int):
    """同方向的成交按时间先后配对，前后不超过 within_ns 才配。一笔可以拆开配给几笔。"""
    pairs, alone_x, alone_y = [], [], []
    i = j = 0
    left_x, left_y = [f.qty for f in x], [f.qty for f in y]
    while i < len(x) and j < len(y):
        late = x[i].ts_ns - y[j].ts_ns
        if abs(late) <= within_ns:
            qty = min(left_x[i], left_y[j])
            pairs.append((x[i], y[j], qty))
            left_x[i] -= qty
            left_y[j] -= qty
        elif late < 0:
            alone_x.append((x[i], left_x[i]))
            left_x[i] = 0
        else:
            alone_y.append((y[j], left_y[j]))
            left_y[j] = 0
        i += left_x[i] == 0
        j += left_y[j] == 0
    alone_x += [(f, q) for f, q in zip(x[i:], left_x[i:], strict=True)]
    alone_y += [(f, q) for f, q in zip(y[j:], left_y[j:], strict=True)]
    return pairs, alone_x, alone_y


def _position_gap(
    x: list[_Fill], y: list[_Fill], unit: int, start_ns: int, end_ns: int, limit: int
):
    """两条持仓轨迹的差，按最近一次成交价折成金额。返回（金额 × 时间 的总和，超过 limit 的各段）。"""  # fmt: skip
    events = sorted([(f.ts_ns, 0, f) for f in x] + [(f.ts_ns, 1, f) for f in y], key=lambda e: e[:2])  # fmt: skip
    held, area, runs, price = [0, 0], 0, [], 0
    for k, (t, who, f) in enumerate(events):
        held[who] += f.side * f.qty
        price = f.price
        until = events[k + 1][0] if k + 1 < len(events) else end_ns
        begin = max(t, start_ns)
        if until <= begin:
            continue  # 同一时刻还有别的成交，或者还没进窗口
        gap = abs(held[0] - held[1]) * price * unit
        area += gap * (until - begin)
        if gap <= limit:
            continue
        if runs and runs[-1]["to_ns"] == begin:  # 接着上一段
            runs[-1]["to_ns"] = until
        else:
            runs.append({"ts_ns": begin, "to_ns": until, "gap": 0})
        if gap > runs[-1]["gap"]:  # 记下差得最多的那一刻两边各有多少
            runs[-1] |= {"gap": gap, "live": held[0], "backtest": held[1]}
    return area, runs


def _equity_at(equity, at_ns: int, name: str) -> int:
    times, values = np.asarray(equity["ts_ns"]), np.asarray(equity["equity"])
    if values.dtype.kind not in "iu":
        raise AlignError(f"{name}的权益要是整数")
    i = int(np.searchsorted(times, at_ns, side="right")) - 1
    # 每分钟一条。隔太久说明那段时间没在跑，拿更早的权益顶替会算错当天的收益
    if i < 0 or at_ns - int(times[i]) > 5 * MINUTE_NS:
        raise AlignError(f"{name}在 {at_ns} 前 5 分钟内没有权益记录")
    return int(values[i])
