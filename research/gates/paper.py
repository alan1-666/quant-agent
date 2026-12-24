"""晋级门 5：模拟盘连续跑满 14 天，最近 14 天和同期回测对得上。过了以后由人批准（门 6，research/approval）。

前提是行情一致、策略一致这两项已经对过（架构文档 §7.3）；这里只看第三项，成交带来的偏差。

为什么只比最近 14 天，不从进模拟盘那天比起：模拟盘从空仓开始，回测早就拿着仓位了。隔几天才换仓的策略，
要等到下一个换仓日两边的仓位才一样，在那之前差出来的收益不是谁的错。从头比的话，这一截永远留在累计值里，
跑多久都过不了。只比最近 14 天，这一截过两周就出去了，阈值对应的天数也固定。

现货另外还要两边同时足额开始，见 _spot_data。
"""

import json
import tempfile
from collections.abc import Callable
from dataclasses import asdict, dataclass, replace
from datetime import UTC, datetime
from pathlib import Path

import numpy as np
from psycopg.types.json import Jsonb

from research.align import compare, load
from research.data.colfile import read_dataset, write_dataset
from research.gates.evaluate import START
from research.gates.gates import fingerprint
from research.mcp_server.server import DAY_NS, Config
from research.registry import spec, store

MIN_DAYS = 14  # 至少连续跑满这么多天，比的也是最近这么多天
MIN_COVER = 0.95  # 一天里至少这么多分钟有权益记录，才算跑满
EDGE_NS = 5 * 60 * 10**9  # 比对的起点和终点前这么久以内要有权益记录，和 research.align 要求的一样
METRICS = {
    "unmatched": "落单占比", "price_bp": "成交价差（基点）", "position_gap": "持仓差",
    "fee_bp": "手续费差（基点）", "return_bp": "收益差（基点）",
}  # fmt: skip


@dataclass(frozen=True)
class Deviation:
    """同一段时间模拟盘和回测差多少。阈值和判断都在比对函数那边，这里只认结论，数字留给人看。"""

    ok: bool
    paper_return: float
    backtest_return: float
    paper_fills: int
    backtest_fills: int
    breaches: list[str]  # 超了阈值的，一条一句话
    metrics: dict[str, float]


# （配置，数据库连接，部署，模块，开始，结束）→ 偏差。时间是 UTC 纳秒，都在零点。
Compare = Callable[[Config, object, dict, bytes, int, int], Deviation]


def _spot_data(cfg: Config, conn, d: dict, wasm: bytes, known: dict[int, dict], out: Path) -> Config:  # fmt: skip
    """现货的同期回测和模拟盘从同一根 K 线、同样足额的本金开始。把行情切到那时候往前正好够预热，写进 out。

    永续一直按初始资金下单，之前赚了亏了不影响现在的仓位，从头跑就行。现货按本金和手里的权益里小的那个下单，
    从头跑的回测带着上线之前的盈亏，只要有一边亏过本金，两边的数量、调仓次数和手续费就一直不一样，过多久都一样。
    """
    minutes, count = spec.bars(wasm)
    bar = minutes * 60 * 10**9
    who = (d["paper_account_id"], d["strategy_id"], store.entered_paper(conn, d["candidate_id"]))
    first = "select min(ts_ns) as ts from {} where account_id = %s and strategy_id = %s and mode = 'paper' and ts_ns >= %s"
    seen, traded = (conn.execute(first.format(t), who).fetchone()["ts"] for t in ("live_equity", "live_fill"))  # fmt: skip
    # 装上以后第一根收盘的 K 线。权益每分钟才记一次，抢在第一条权益之前成交的，按成交算
    start = -(-seen // bar) * bar
    if traded is not None:
        start = min(start, traded // bar * bar)
    since = start - count * bar
    for i in (known[i] for i in d["instruments"]):
        path = Path(i["venue"]) / i["symbol"] / "bars"
        columns = read_dataset(cfg.data_dir / path)
        times = columns["open_time_ns"]
        if times[0] > since:
            raise RuntimeError(f"模拟盘从 {_utc(start)} 跑起，往前预热要从 {_utc(since)} 的行情，{cfg.data_dir / path} 从 {_utc(int(times[0]))} 才有")  # fmt: skip
        at = np.searchsorted(times, since)
        write_dataset(out / path, {k: v[at:] for k, v in columns.items()})
    return replace(cfg, data_dir=out)


def aligned(cfg: Config, conn, d: dict, wasm: bytes, start_ns: int, end_ns: int) -> Deviation:
    """跑一遍同期回测，交给对齐测试的第三项去比。两边的字段名只在这里对一次。"""
    end = datetime.fromtimestamp(end_ns // 10**9, UTC).date()
    params = {"from": START.isoformat(), "to": end.isoformat(), "fee_mult": 1.0, "slip_mult": 1.0, "algo": "passive",
              "capital": d["capital"], "leverage_bp": d["leverage_bp"]}  # fmt: skip
    known = load.instruments(cfg.refdata, cfg.data_dir)
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp)
        (out / "strategy.wasm").write_bytes(wasm)
        spot = known[d["instruments"][0]].get("kind") == "spot"  # 一个策略只能用一个场所的品种
        use = _spot_data(cfg, conn, d, wasm, known, out / "data") if spot else cfg
        code, stderr = cfg.run_backtest(use, out / "strategy.wasm", params, out)
        if code not in (0, 3):
            raise RuntimeError(f"回测程序退出码 {code}：{stderr.strip()}")
        book, capital = load.backtest_book(out)
        leverage_bp = json.loads((out / "result.json").read_text())["params"]["leverage_bp"]
    if (last := int(book.equity["ts_ns"][-1])) < end_ns:
        raise RuntimeError(f"{cfg.data_dir} 里的行情只到 {_utc(last)}，模拟盘要比到 {_utc(end_ns)}。"
                           "当月的行情先用 research.align.fetch 取，再把 QUANT_DATA_DIR 指到它写的那份")  # fmt: skip
    if (capital, leverage_bp) != (d["capital"], d["leverage_bp"]):
        raise RuntimeError(f"回测用的资金和杠杆是 {capital}、{leverage_bp}，模拟盘是 {d['capital']}、{d['leverage_bp']}，没法比")  # fmt: skip
    live = load.live_book(conn, d["paper_account_id"], d["strategy_id"])
    first, entered = int(book.equity["ts_ns"][0]), store.entered_paper(conn, d["candidate_id"])
    mine, theirs = live.fills["ts_ns"], book.fills["ts_ns"]
    # 行情给短了，回测到比对开始时还在预热，手里是空的。硬比会把好的模拟盘说成有偏差
    if first > start_ns or ((mine >= entered) & (mine <= start_ns)).any() and not (theirs <= start_ns).any():  # fmt: skip
        raise RuntimeError(f"到比对的起点 {_utc(start_ns)}，同期回测还没开始交易：{cfg.data_dir} 里的行情从 {_utc(first - 60 * 10**9)} 才有，"
                           f"多半是没预热完。research.align.fetch 的 --from 要从进模拟盘那天（{_utc(entered)[:10]}）再往前数，够策略预热")  # fmt: skip
    r = compare.compare_fills(live, book, known, capital, start_ns, end_ns, compare.load_rules())  # fmt: skip
    s = r.summary
    return Deviation(
        ok=r.ok, paper_return=s["live_return"], backtest_return=s["backtest_return"],
        paper_fills=s["live_fills"], backtest_fills=s["backtest_fills"],
        breaches=[f"{METRICS[b['metric']]}是 {b['value']:.4g}，阈值 {b['limit']:g}" for b in r.breaches],
        metrics={m: s[m] for m in METRICS},
    )  # fmt: skip


def full_days(conn, strategy_id: int, account_id: int, since_ns: int, now_ns: int) -> tuple[int, int]:  # fmt: skip
    """最近一段连续跑满的日子，返回（开始，结束）纳秒，都在零点；没有就是 (0, 0)。

    中间断过一天就从头数：断了以后两边的持仓不一样，再比就没有意义。
    两头的零点要能取到权益，才算得出这段时间的收益。取不到的（比如第一天是 00:30 才启动的）往里缩到能取到的零点。
    """
    mine = "from live_equity where strategy_id = %(id)s and account_id = %(account)s and mode = 'paper' and ts_ns >= %(since)s and ts_ns <= %(today)s"
    args = {"id": strategy_id, "account": account_id, "since": since_ns, "today": now_ns // DAY_NS * DAY_NS,
            "day": DAY_NS, "need": MIN_COVER * 1440, "edge": EDGE_NS}  # fmt: skip
    full = {r["day"] for r in conn.execute(
        f"select ts_ns / %(day)s as day {mine} group by 1 having count(distinct ts_ns / 60000000000) >= %(need)s", args)}  # fmt: skip
    if not full:
        return 0, 0
    first = last = max(full)
    while first - 1 in full:
        first -= 1
    # 每条记录归到它后面最近的零点，正好在零点的归自己
    edges = [r["day"] for r in conn.execute(
        f"select distinct (ts_ns + %(day)s - 1) / %(day)s as day {mine} "
        "and (ts_ns + %(day)s - 1) / %(day)s * %(day)s - ts_ns <= %(edge)s", args)]  # fmt: skip
    edges = [d for d in edges if first <= d <= last + 1]
    return (min(edges) * DAY_NS, max(edges) * DAY_NS) if edges else (0, 0)


def _utc(ns: int) -> str:
    return f"{datetime.fromtimestamp(ns // 10**9, UTC):%Y-%m-%d %H:%M}"


def why_short(conn, d: dict, since_ns: int, now_ns: int) -> list[str]:
    """没跑满，把看得见的原因列出来：账户上写的是别的策略，或者从哪天起断的。"""
    args = {"id": d["strategy_id"], "account": d["paper_account_id"], "since": since_ns, "now": now_ns,
            "day": DAY_NS, "need": MIN_COVER * 1440}  # fmt: skip
    seen = "from live_equity where account_id = %(account)s and ts_ns between %(since)s and %(now)s"
    out = [
        f"账户 {d['paper_account_id']} 上还有策略 {r['strategy_id']}（{r['mode']}）的权益记录，登记库里这个账户该跑策略 {d['strategy_id']}（paper）"
        for r in conn.execute(f"select distinct strategy_id, mode {seen} and (strategy_id, mode) <> (%(id)s, 'paper') order by 1, 2", args)
    ]  # fmt: skip
    # 只看过完的整天。一条记录都没有的日子也要列出来，所以从日历出发去连
    short = conn.execute(
        "select day, count(distinct e.ts_ns / 60000000000) as n "
        "from generate_series((%(since)s + %(day)s - 1) / %(day)s, %(now)s / %(day)s - 1) as day "
        "left join live_equity e on e.account_id = %(account)s and e.strategy_id = %(id)s and e.mode = 'paper' "
        "and e.ts_ns >= day * %(day)s and e.ts_ns < (day + 1) * %(day)s "
        "group by day having count(distinct e.ts_ns / 60000000000) < %(need)s order by day desc", args).fetchall()  # fmt: skip
    if short:
        r = short[0]
        out.append(f"有 {len(short)} 天没跑满，最近的是 {_utc(r['day'] * DAY_NS)[:10]}，1440 分钟里只有 {r['n']} 分钟有权益记录")  # fmt: skip
    return out


def _late_start(conn, d: dict, since_ns: int, start_ns: int) -> list[str]:
    """没对上时补一句：从 since_ns（进来或者断过以后）起的第一次成交，落在比对的 14 天之内的话，
    之前两边的仓位本来就可能不一样。刚进来是空仓；断的那几天可能正好错过一次换仓，拿的还是旧仓位。
    """
    moved = conn.execute(
        "select min(ts_ns) as ts from live_fill where account_id = %s and strategy_id = %s and mode = 'paper' and ts_ns >= %s",
        (d["paper_account_id"], d["strategy_id"], since_ns)).fetchone()["ts"]  # fmt: skip
    if moved is None or moved <= start_ns:
        return []
    again = (-(-moved // DAY_NS) + MIN_DAYS) * DAY_NS
    return [f"模拟盘从 {_utc(since_ns)[:10]} 连续跑起，到 {_utc(moved)} 才第一次成交，在那之前两边的仓位可能本来就不一样。"
            f"{_utc(again)[:10]} 以后再跑一次，那几天就不在比对的 {MIN_DAYS} 天里了"]  # fmt: skip


def run_paper_gate(cfg: Config, conn, candidate_id: int, compare: Compare, now_ns: int) -> dict:
    d = next((d for d in store.deployments(conn) if d["candidate_id"] == candidate_id), None)
    if d is None or d["stage"] != "PAPER":
        raise ValueError(f"候选 {candidate_id} 不在模拟盘")
    since = store.entered_paper(conn, candidate_id)
    run, end = full_days(conn, d["strategy_id"], d["paper_account_id"], since, now_ns)
    days, start = (end - run) // DAY_NS, max(run, end - MIN_DAYS * DAY_NS)
    detail = {"days": days, "start_ns": start, "end_ns": end}
    if days < MIN_DAYS:
        detail["failures"] = [f"连续跑满的只有 {days} 天，至少要 {MIN_DAYS} 天", *why_short(conn, d, since, now_ns)]  # fmt: skip
    else:
        got = compare(cfg, conn, d, store.wasm(conn, candidate_id), start, end)
        detail |= asdict(got) | {"failures": list(got.breaches)}
        if not got.paper_fills or not got.backtest_fills:
            detail["failures"].append("有一边没有成交，看不出偏差")
        elif not got.ok and not got.breaches:
            detail["failures"].append("比对没通过，但没说是哪一项")
        if detail["failures"]:
            detail["failures"] += _late_start(conn, d, since if run - since < DAY_NS else run, start)  # fmt: skip
    passed = not detail["failures"]
    conn.execute(
        "insert into gate_result (candidate_id, gate, env_sha256, passed, detail) values (%s, 5, %s, %s, %s) "
        "on conflict (candidate_id, gate, env_sha256) do update set passed = excluded.passed, detail = excluded.detail, created = now()",
        (candidate_id, fingerprint(cfg), passed, Jsonb(json.loads(json.dumps(detail)))),
    )
    return {"gate": 5, "passed": passed, "detail": detail}


def describe(candidate_id: int, result: dict) -> str:
    d = result["detail"]
    text = f"候选 {candidate_id}：模拟盘连续跑满 {d['days']} 天"
    if "metrics" in d:
        text += (
            f"，比的是最近 {MIN_DAYS} 天"
            f"\n  收益 模拟盘 {d['paper_return']:.2%}，回测 {d['backtest_return']:.2%}"
            f"\n  成交 模拟盘 {d['paper_fills']} 笔，回测 {d['backtest_fills']} 笔"
            f"\n  偏差 {'，'.join(f'{METRICS.get(k, k)} {v:.4g}' for k, v in d['metrics'].items())}"
        )
    return text + ("\n  过了门 5，可以由人批准" if result["passed"] else "\n  没过：" + "；".join(d["failures"]))  # fmt: skip
