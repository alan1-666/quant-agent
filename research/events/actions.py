"""公司行动表：正股什么时候分红、拆股，两家交易所各怎么处理，币安实际结了多少。

    python -m research.events.actions --root data

先取好原料（research.events.sources）再跑：填表，拿币安的结算记录逐条核对，导出 <root>/corp_actions.json。
可以反复跑，内容没变就一行都不会多。有没说明过的问题时退出码 3。
"""

import argparse
import json
import sys
from collections import Counter, defaultdict
from datetime import UTC, date, datetime, time, timedelta
from decimal import Decimal
from pathlib import Path
from typing import NamedTuple
from zoneinfo import ZoneInfo

from research.registry import store
from research.stocks import identity, sessions

CONFIG = Path(__file__).parents[2] / "config"
TOLERANCE = Decimal("0.02")  # 差这么多以内算对得上：汇率取的不是同一刻，雅虎的金额只有三位小数
NEAR = timedelta(hours=1)  # 特别结算比规定的时刻晚一两秒，差得更多的就不是这一次


class Key(NamedTuple):
    figi: str
    kind: str
    ex_date: date


class Version(NamedTuple):
    amount: Decimal | None
    currency: str | None
    shares_new: int | None
    shares_old: int | None
    estimated: bool
    known_at: datetime | None  # None 是没查到公布时间
    source: str


class Finding(NamedTuple):
    symbol: str
    day: date
    what: str
    note: str | None  # 有说明的，人已经看过


class Inputs(NamedTuple):
    """配置和原料，都是读进来的 JSON。"""

    stocks: identity.Table
    rules: dict
    manual: dict
    yahoo: dict
    binance: dict
    hyperliquid: dict


# ---- 按规则推时刻（纯函数）----


def moment(when: str, market: str, zone: str, ex_date: date) -> datetime:
    """规则里的时刻换成 UTC。写法见 venue_rules.json 的说明。"""
    day, clock = when.split()
    if clock not in ("open", "close"):
        local = ex_date - timedelta(day == "eve")
        return datetime.combine(local, time.fromisoformat(clock), ZoneInfo(zone)).astimezone(UTC)
    if market not in sessions.HOURS:
        raise ValueError(f"没有 {market} 的交易时段")
    spans = sessions.sessions(market, ex_date - timedelta(10), ex_date)
    midnight = datetime.combine(ex_date, time(), ZoneInfo(zone)).timestamp() * 1000
    today = [s for s in spans if s[2] == "REGULAR" and s[0] >= midnight]
    before = [s for s in spans if s[2] == "REGULAR" and s[0] < midnight]
    if not today:
        raise ValueError(f"{ex_date} 不是 {market} 的交易日")
    return datetime.fromtimestamp((before[-1][1] if day == "last" else today[0][0]) / 1000, UTC)


def plan(rules: dict, venue: str, symbol: str, market: str, key: Key, mine: dict) -> dict:
    """这个合约怎么处理、几点动手。mine 是手工写的，盖过常规；点了名的规则优先，同一种里取当时最新的。"""
    fit = [
        r for r in rules["rules"]
        if (r["venue"], r["kind"]) == (venue, key.kind)
        and symbol in r.get("symbols", [symbol])
        and r["since"] <= key.ex_date.isoformat()
    ]  # fmt: skip
    if not fit:
        raise ValueError(f"{venue} 在 {key.ex_date} 还没有处理 {key.kind} 的规则")
    rule, place = max(fit, key=lambda r: ("symbols" in r, r["since"])), rules["markets"][market]

    def at(name: str, usual: str | None) -> datetime | None:
        if name in mine:
            return datetime.fromisoformat(mine[name])
        return usual and moment(usual, market, place["zone"], key.ex_date)

    effective = at("effective", rule.get("effective", place["ex_from"]))
    reduce_only, resume = at("reduce_only", None), at("resume", rule.get("resume"))
    if "reduce_only_min" in rule:
        reduce_only = reduce_only or effective - timedelta(minutes=rule["reduce_only_min"])
        resume = resume or effective + timedelta(minutes=rule["resume_min"])
    return {
        "treatment": rule["treatment"], "source": mine.get("source", rule["source"]), "note": mine.get("note"),
        "reduce_only_at": reduce_only, "effective_at": effective, "resume_at": resume,
    }  # fmt: skip


def exchange_rate(fx: dict, currency: str, units: str, day: date) -> Decimal:
    """合约的一个计价单位合多少 currency：一般是 1 美元，units 空着的合约价格就是港币数。没有当天的汇率用之前最近的。"""

    def per_dollar(currency: str) -> Decimal:
        known = [rate for d, rate in fx.get(currency, []) if d <= day.isoformat()]
        if currency == "USD" or known:
            return Decimal(known[-1] if known else 1)
        raise ValueError(f"没有 {currency} 在 {day} 的汇率")

    return per_dollar(currency) / (Decimal(1) if units else per_dollar("HKD"))


# ---- 合并成事件 ----


def from_yahoo(inputs: Inputs) -> dict[Key, Version]:
    out = {}
    for ticker, figi in {s.ticker: s.figi for s in inputs.stocks.values()}.items():
        stock, source = inputs.yahoo["stocks"][ticker], f"雅虎 {ticker}"
        for day, amount in stock["dividends"]:
            key = Key(figi, "cash_dividend", date.fromisoformat(day))
            out[key] = Version(Decimal(amount), stock["currency"], None, None, False, None, source)
        for day, new, old in stock["splits"]:
            key = Key(figi, "split", date.fromisoformat(day))
            out[key] = Version(None, None, new, old, False, None, source)
    return out


def from_manual(inputs: Inputs) -> dict[Key, dict]:
    """corp_actions.json 里的每件事，versions 换成 Version。没写 versions 的只是给合约加说明，金额仍用雅虎的。"""
    figi = {s.ticker: s.figi for s in inputs.stocks.values()}
    out = {}
    for e in inputs.manual["events"]:
        key = Key(figi[e["ticker"]], e["kind"], date.fromisoformat(e["ex_date"]))
        if key in out:
            raise ValueError(f"corp_actions.json 里 {e['ticker']} {e['ex_date']} 写了两遍")
        versions = [
            Version(
                Decimal(v["amount"]) if "amount" in v else None, e.get("currency"), *v.get("shares", (None, None)),
                v.get("estimated", False), datetime.fromisoformat(v["known"]) if "known" in v else None, v["source"],
            )
            for v in e.get("versions", [])
        ]  # fmt: skip
        if len(versions) > 1 and not all(v.known_at for v in versions):
            raise ValueError(
                f"corp_actions.json 里 {e['ticker']} {e['ex_date']} 有几个版本，都要写 known"
            )
        out[key] = {**e, "versions": versions}
    return out


# ---- 写表 ----


def add_versions(conn, key: Key, versions: list[Version], status: str, ex_at: datetime, now: datetime) -> None:  # fmt: skip
    """和库里最后几行一样就不动，不一样就整串接在后面：以后面的为准。
    没查到公布时间的：头一次当作除息那一刻才知道，后来变了的当作现在才知道。"""
    rows = conn.execute("select * from corp_action where (figi, kind, ex_date) = (%s, %s, %s) order by version", key).fetchall()  # fmt: skip

    def same(row: dict, v: Version) -> bool:
        content = tuple(row[f] for f in Version._fields[:5]) == v[:5]
        return content and v.known_at in (None, row["known_at"])

    tail = rows[-len(versions) :]
    if len(tail) == len(versions) and all(map(same, tail, versions)):
        return
    for n, v in enumerate(versions, len(rows) + 1):
        known = v.known_at or (now if rows else ex_at)
        conn.execute(
            "insert into corp_action (figi, kind, ex_date, version, amount, currency, shares_new, shares_old, estimated, known_at, status, source) "
            "values (%s, %s, %s, %s, %s, %s, %s, %s, %s, %s, %s, %s)",
            (*key, n, *v[:5], known, status, v.source),
        )


ACTION = ("treatment", "reduce_only_at", "effective_at", "resume_at", "source", "fx", "note")


def put_action(conn, key: Key, venue: str, symbol: str, row: dict) -> None:
    conn.execute(
        f"insert into venue_action (figi, kind, ex_date, venue, symbol, {', '.join(ACTION)}) values ({', '.join(['%s'] * (5 + len(ACTION)))})",
        (*key, venue, symbol, *(row.get(c) for c in ACTION)),
    )


def fill(conn, inputs: Inputs, now: datetime) -> list[Finding]:
    """把雅虎和手工的合成事件写进两张表。corp_action 只追加，venue_action 整张重算。返回填的时候发现的问题。"""
    contracts, problems = defaultdict(list), []
    for (venue, symbol), stock in inputs.stocks.items():
        ms = inputs.binance[symbol]["listed_ms"] if venue == "binance_um" else inputs.hyperliquid[symbol]  # fmt: skip
        contracts[stock.figi].append((venue, symbol, stock, datetime.fromtimestamp(ms / 1000, UTC)))
    conn.execute("delete from venue_action")
    yahoo, manual = from_yahoo(inputs), from_manual(inputs)
    for key in sorted(yahoo.keys() | manual.keys()):
        place = inputs.rules["markets"][contracts[key.figi][0][2].market]
        ex_at = moment(place["ex_from"], "", place["zone"], key.ex_date)
        written = manual.get(key, {"versions": []})
        versions = written["versions"] or ([yahoo[key]] if key in yahoo else [])
        overrides, rows = dict(written.get("contracts", {})), []
        for venue, symbol, stock, listed in contracts[key.figi]:
            mine = overrides.pop(symbol, {})
            if ex_at < listed:
                continue
            try:
                row = plan(inputs.rules, venue, symbol, stock.market, key, mine)
                if key.kind == "cash_dividend" and versions:
                    row["fx"] = exchange_rate(inputs.yahoo["fx"], versions[-1].currency, stock.units, row["effective_at"].date())  # fmt: skip
            except ValueError as e:
                problems.append(Finding(symbol, key.ex_date, str(e), None))
                continue
            rows.append((venue, symbol, row))
        if overrides:
            problems += [Finding(s, key.ex_date, "手工写了它，但它不是这只正股的合约", None) for s in overrides]  # fmt: skip
        if not rows:
            continue
        symbol = rows[0][1]
        if not versions:
            problems.append(Finding(symbol, key.ex_date, "手工那份没写金额，雅虎也没有", None))
            continue
        if key.kind == "split" and versions[0].known_at is None:
            problems.append(Finding(symbol, key.ex_date, "拆股要手工补上公布时间和停盘时刻", None))
        if written["versions"] and key in yahoo:
            problems += disagree(inputs, symbol, key, versions[-1], yahoo[key], written.get("yahoo"))  # fmt: skip
        status = "verified" if written["versions"] else "unverified"
        add_versions(conn, key, versions, status, ex_at, now)
        for venue, symbol, row in rows:
            put_action(conn, key, venue, symbol, row)
    return problems


def disagree(inputs: Inputs, symbol: str, key: Key, mine: Version, yahoo: Version, seen: str | None) -> list[Finding]:  # fmt: skip
    """手工写的和雅虎的对一遍，防止抄错。seen 是人看过、认定不对的那个雅虎金额。"""
    if key.kind == "split":
        a, b = (mine.shares_new, mine.shares_old), (yahoo.shares_new, yahoo.shares_old)
        ok = a == b
    else:
        a, b = (v.amount / exchange_rate(inputs.yahoo["fx"], v.currency, "1", key.ex_date) for v in (mine, yahoo))  # fmt: skip
        ok = abs(a / b - 1) <= TOLERANCE or (seen and Decimal(seen) == yahoo.amount)
    return [] if ok else [Finding(symbol, key.ex_date, f"手工写的 {a} 和雅虎的 {b} 对不上", None)]


# ---- 拿实际结算核对 ----


def settle(conn, inputs: Inputs) -> tuple[Counter, list[Finding]]:
    """逐条对币安的分红结算：对上的写回实际金额，差太多、该结没结、不该结却结了的都报出来。"""
    left = {s: {datetime.fromtimestamp(t / 1000, UTC): -Decimal(rate) * Decimal(mark) for t, rate, mark in d["special"]} for s, d in inputs.binance.items()}  # fmt: skip
    rows = conn.execute(
        "select v.*, c.amount, c.version from venue_action v "
        "join (select distinct on (figi, kind, ex_date) * from corp_action order by figi, kind, ex_date, version desc) c "
        "using (figi, kind, ex_date) where v.venue = 'binance_um' and v.kind = 'cash_dividend'"
    ).fetchall()
    count, findings = Counter(), []
    for r in rows:
        symbol, due, paid = r["symbol"], r["effective_at"], left[r["symbol"]]
        at = next((t for t in paid if abs(t - due) < NEAR), None)
        ok = what = ""
        if at is None and r["treatment"] == "none":
            ok = "规则说不结，也没结"
        elif at is None and due.timestamp() * 1000 > inputs.binance[symbol]["through_ms"]:
            ok = "还没到时候"
        elif at is None:
            what = "该结没结"
        else:
            amount = paid.pop(at)
            conn.execute(
                "update venue_action set actual_at = %s, actual_amount = %s where (figi, kind, ex_date, venue, symbol) = (%s, %s, %s, %s, %s)",
                (at, amount, r["figi"], r["kind"], r["ex_date"], r["venue"], symbol),
            )
            off = amount * r["fx"] / r["amount"] - 1
            if r["treatment"] == "none":
                what = f"规则说不结，却结了 {amount:.4f}"
            elif abs(off) > TOLERANCE:
                what = f"结了，但金额差 {off:+.1%}"
            else:
                ok = "结了，对得上"
                conn.execute(
                    "update corp_action set status = 'verified' where (figi, kind, ex_date, version) = (%s, %s, %s, %s)",
                    (r["figi"], r["kind"], r["ex_date"], r["version"]),
                )
        if ok:
            count[ok] += 1
        else:
            findings.append(Finding(symbol, r["ex_date"], what, r["note"]))
    seen = {(s["symbol"], s["day"]): s["note"] for s in inputs.manual["strays"]}
    for symbol, paid in left.items():
        for at, amount in paid.items():
            what, day = f"结了 {amount:.4f}，但查不到正股的分红", at.date()
            findings.append(Finding(symbol, day, what, seen.get((symbol, day.isoformat()))))
    return count, findings


# ---- 导出 ----


def _ns(at: datetime | None) -> int | None:
    return at and int(at.timestamp()) * 1_000_000_000


def through(yahoo: dict) -> int:
    """正股的分红、拆股查到哪一刻为止，纳秒。雅虎没说是什么时候取的，拿汇率表的最后一天算，只会偏早。
    回测的行情超过这一刻就拒绝跑：后面有没有分红还不知道。"""
    last = max(day for rates in yahoo["fx"].values() for day, _ in rates)
    return _ns(datetime.combine(date.fromisoformat(last), time(), UTC))


def export(conn) -> list[dict]:
    """给回测和交易机读的：一个合约一件事一条，按生效时刻排。金额换成合约的计价单位，数值都是十进制字符串。"""
    rows = conn.execute(
        "select v.*, c.version, c.amount, c.shares_new, c.shares_old, c.estimated, c.known_at "
        "from venue_action v join corp_action c using (figi, kind, ex_date) "
        "order by v.venue, v.symbol, v.effective_at, v.kind, c.version"
    ).fetchall()
    out: dict[tuple, dict] = {}
    for r in rows:
        item = out.setdefault((r["venue"], r["symbol"], r["kind"], r["ex_date"]), {
            "venue": r["venue"], "symbol": r["symbol"], "kind": r["kind"], "ex_date": r["ex_date"].isoformat(), "treatment": r["treatment"],
            "reduce_only_ns": _ns(r["reduce_only_at"]), "effective_ns": _ns(r["effective_at"]), "resume_ns": _ns(r["resume_at"]),
            "versions": [],
        })  # fmt: skip
        what = (
            {"shares_new": r["shares_new"], "shares_old": r["shares_old"]}
            if r["kind"] == "split"
            else {"amount": f"{r['amount'] / r['fx']:.8f}"}
        )
        item["versions"].append({"known_ns": _ns(r["known_at"]), "estimated": r["estimated"], **what})  # fmt: skip
    return list(out.values())


def load(root: Path) -> Inputs:
    def read(path: Path) -> dict:
        return json.loads(path.read_text(encoding="utf-8"))

    raw = [read(root / "corp" / f"{name}.json") for name in ("yahoo", "binance", "hyperliquid")]
    inputs = Inputs(identity.load(), read(CONFIG / "venue_rules.json"), read(CONFIG / "corp_actions.json"), *raw)  # fmt: skip
    have = {"binance_um": inputs.binance, "hyperliquid_xyz": inputs.hyperliquid}
    gone = {symbol for venue, symbol in inputs.stocks if symbol not in have[venue]}
    gone |= {s.ticker for s in inputs.stocks.values()} - inputs.yahoo["stocks"].keys()
    if gone:  # 少一个就会悄悄漏掉它的分红
        sys.exit(f"stocks.csv 里有、原料里没有，先重新取一遍：{'、'.join(sorted(gone))}")
    return inputs


def main(argv: list[str] | None = None) -> None:
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("--root", type=Path, required=True)
    args = p.parse_args(argv)
    inputs = load(args.root)
    with store.connect() as conn:
        store.init_schema(conn)
        with conn.transaction():
            findings = fill(conn, inputs, datetime.now(UTC))
            count, more = settle(conn, inputs)
            actions = export(conn)
    path = args.root / "corp_actions.json"
    tmp = path.with_suffix(".part")
    table = {"through_ns": through(inputs.yahoo), "actions": actions}
    tmp.write_text(json.dumps(table, indent=1) + "\n")
    tmp.rename(path)

    findings += more
    print(f"{path}：{len(actions)} 条，", "、".join(f"{k} {n}" for k, n in sorted(count.items())))
    for title, some in (("已经说明的", [f for f in findings if f.note]), ("要人看的", [f for f in findings if not f.note])):  # fmt: skip
        print(f"{title}：{len(some)}")
        for f in sorted(some, key=lambda f: (f.day, f.symbol)):
            print(f"  {f.day} {f.symbol}：{f.what}" + (f"。{f.note}" if f.note else ""))
    if any(not f.note for f in findings):
        sys.exit(3)


if __name__ == "__main__":
    main()
