"""名单里的几十个币：只下载、转换它们在名单里的那些月份。

    python -m research.data.binance universe --dry-run    # 要下几个文件、一共多大，不下载
    python -m research.data.binance universe [--prune]    # 下载、取结算价格、转换、写 refdata.json
    python -m research.data.binance universe --symbol LUNAUSDT
    python -m research.data.binance stocks --to 2026-11  # 登记过编号的股票合约，从上线到那个月，做法一样

一个币可以进出名单几次，几段写进同一个列文件：段内一分钟都不能缺，段和段之间断开，
回测看到断开一天以上就当它下线。名单期内下架的，数据截到下架那一刻。
哪几段时间在名单里还写进 refdata.json 的 members：交易进程的行情没有断开，要靠它才知道谁在名单里。
可以随时中断，重跑会接着来。一个币出问题就排除它，别的照常，最后列出原因、退出码 1。
"""

import json
import shutil
import sys
from concurrent.futures import FIRST_EXCEPTION, ThreadPoolExecutor, wait
from datetime import UTC, datetime
from decimal import Decimal
from pathlib import Path

import httpx
import numpy as np
import polars as pl

from research.data import binance as bn
from research.data.colfile import write_dataset
from research.stocks import identity

REPO = Path(__file__).resolve().parents[2]
Span = tuple[str, str]  # （起始月份，结束月份），含两头
KINDS = ("klines_1m", "funding")
WORKERS = 4  # 数据站是 CDN，但也别一下子开几十个连接

# 滑点按流动性分档：入选期间最冷清的那个月，平均每天成交多少美元 → 滑点。
# 依据是 2026-12-23 的一次盘口快照：20 个币各吃 1000 美元（我们一单几百到一千七），相对中间价最多亏
# 0.9 / 4.0 / 8.1 / 14 个基点，往上取整。取最冷清的月份是宁可多算。表格见 docs/notes/multicoin.md。
SLIPPAGE = [(1e9, "0.0002"), (3e7, "0.0005"), (5e6, "0.001"), (0.0, "0.002")]

# 没有下架日期的永续，exchangeInfo 的 deliveryDate 写的是这个：2100-12-25
NEVER_MS = 4_133_404_800_000

TICK_LIMIT = 0.045  # 风控的价格带是 5%，吃单的保护价自己占 0.5%，剩下的留给一个 tick


def segments(member_months: list[str]) -> list[Span]:
    """把月份并成几段连续的。"""
    out: list[Span] = []
    for m in member_months:
        if out and bn.months(out[-1][1], m)[1:] == [m]:
            out[-1] = (out[-1][0], m)
        else:
            out.append((m, m))
    return out


def member_ns(spans: list[Span], latest: str, delisted_ms: int) -> list[list[int | None]]:
    """refdata.json 里的 members：[[起, 止], …]，纳秒，左闭右开。

    latest 是名单写到的最后一个月。含它的那一段止写 null：名单几个月才重选一次，写成月底的话，
    下个月一到所有币都算不在名单里，仓位会全部平掉。
    """
    out = []
    for first, last in spans:
        end = min(bn.month_end_ms(last) if last < latest else NEVER_MS, delisted_ms)
        out.append([bn._month_ms(first) * 1_000_000, None if end >= NEVER_MS else end * 1_000_000])
    return out


def slippage_for(daily_usd: float) -> str:
    return next(s for floor, s in SLIPPAGE if daily_usd >= floor)


def load_months(root: Path, kind: str, symbol: str, span: Span) -> pl.DataFrame:
    paths = [bn.lake_path(root, kind, symbol, m) for m in bn.months(*span)]
    return pl.concat([pl.read_parquet(p) for p in paths])


# ---- 要下哪些 ----


def wanted(root: Path, members: dict[str, list[str]]) -> list[tuple[str, str, str]]:
    """还没进数据湖的（种类，品种，月份）。湖里有就说明下过、校验过、解析过，原始文件清掉了也不用重下。"""
    return [
        (kind, s, m)
        for s, span in members.items() for m in span for kind in KINDS
        if not bn.lake_path(root, kind, s, m).exists()
    ]  # fmt: skip


def list_files(client: httpx.Client, root: Path, members: dict[str, list[str]]) -> None:
    """用 HEAD 问每个文件多大。问过的记在文件里，中断了重跑接着问。"""
    todo = [(j, bn.source_url(*j)) for j in wanted(root, members)]
    cache = root / "raw/binance_um/sizes.json"
    sizes: dict[str, int | None] = json.loads(cache.read_text()) if cache.exists() else {}

    def ask(url: str) -> None:
        r = bn.fetch(client, url, method="HEAD")
        missing = r.status_code == 404
        sizes[url] = None if missing else int(r.raise_for_status().headers["Content-Length"])

    # 上次是 404 的再问一遍：可能只是当时还没发布
    ask_urls = [url for _, url in todo if sizes.get(url) is None]
    pool = ThreadPoolExecutor(WORKERS)
    try:
        for i, _ in enumerate(pool.map(ask, ask_urls), 1):
            if i % 200 == 0:
                print(f"问了 {i} / {len(ask_urls)} 个", file=sys.stderr)
    finally:
        pool.shutdown(cancel_futures=True)
        cache.parent.mkdir(parents=True, exist_ok=True)
        tmp = cache.with_suffix(".part")
        tmp.write_text(json.dumps(sizes, indent=0, sort_keys=True))
        tmp.rename(cache)
    missing = [url.rsplit("/", 1)[1] for _, url in todo if sizes[url] is None]
    total = sum(sizes[url] or 0 for _, url in todo)
    n_months = sum(map(len, members.values()))
    print(f"{len(members)} 个币、{n_months} 个币月，一共 {n_months * len(KINDS)} 个文件，已有 {n_months * len(KINDS) - len(todo)} 个")  # fmt: skip
    print(f"要下 {len(todo)} 个文件，{total / 1e9:.2f} GB（每个另有一个不到 1 KB 的校验文件）")
    print(f"转换后的列文件约 {n_months * 30.4 * 1440 * 6 * 8 / 1e9:.1f} GB，另有同样量级的 Parquet")  # fmt: skip
    if missing:
        print(f"数据站上没有的 {len(missing)} 个：{'、'.join(missing[:20])}")


# ---- 下载 ----


def download(client: httpx.Client, root: Path, jobs: list[tuple[str, str, str]]) -> None:
    def one(job: tuple[str, str, str]) -> None:
        bn.to_lake(root, *job, bn.download(client, root, *job))

    pool = ThreadPoolExecutor(WORKERS)
    futures = [pool.submit(one, job) for job in jobs]
    try:
        wait(futures, return_when=FIRST_EXCEPTION)
    finally:
        pool.shutdown(cancel_futures=True)  # 一个失败，排着队的都不再发
    errors = [e for f in futures if not f.cancelled() and (e := f.exception())]
    # 几个文件同时失败时先报限频：报成别的，外面会只排除这个币，接着发下一个的请求
    if errors:
        raise next((e for e in errors if isinstance(e, bn.RateLimited)), errors[0])


def settle(client: httpx.Client, root: Path, symbol: str, spans: list[Span]) -> None:
    """取结算用的价格。已经盖住所有结算、也标了哪次是分红的，就跳过。"""
    path = root / "lake/binance_um/funding_mark" / f"{symbol}.parquet"
    if path.exists() and (root / "lake/binance_um/index_1h" / path.name).exists():
        times = pl.concat([load_months(root, "funding", symbol, s) for s in spans])["calc_time_ms"]
        old = pl.read_parquet(path)
        have, need = (bn.snap_funding_time(t.to_numpy(), symbol) for t in (old["calc_time_ms"], times))  # fmt: skip
        if "special" in old.columns and np.isin(need, have).all():
            return
    bn.fetch_settle_spans(client, root, symbol, spans)


# ---- 转换 ----


def convert(root: Path, symbol: str, spans: list[Span], price_exp: int, delisted_ms: int | None, listed_ms: int = 0) -> dict:  # fmt: skip
    """几段数据湖 → 一份列文件。delisted_ms 是下架时刻，从那一刻起的都不要：
    下架以后官方文件里还有成交量为 0 的平线，留着就等于让策略在一个不存在的市场里拿着仓位。
    listed_ms 是上线时刻，之前的也不要：开放交易的前两三天，币安就已经有资金费的结算记录了。"""
    cut = delisted_ms or bn.month_end_ms("9998-12")
    if any(bn._month_ms(first) >= cut for first, _ in spans):
        raise bn.DataError(f"{symbol}：有一段整个在下架之后，名单不对")
    marks = pl.read_parquet(root / "lake/binance_um/funding_mark" / f"{symbol}.parquet")
    index = pl.read_parquet(root / "lake/binance_um/index_1h" / f"{symbol}.parquet")
    marks, filled = bn.fill_marks(
        marks.filter(pl.col("calc_time_ms") <= cut), index, f"{symbol} 资金费"
    )
    bars, funding = [], []
    for first, last in spans:
        label = f"{symbol} {first} 到 {last}"
        start, end = max(bn._month_ms(first), listed_ms), min(bn.month_end_ms(last), cut)
        k = load_months(root, "klines_1m", symbol, (first, last))
        k = k.filter(pl.col("open_time_ms") < cut)
        bars.append(bn.build_bars([k], price_exp, f"{label} K 线"))
        t = k["open_time_ms"]
        if t[0] != start or t[-1] != end - bn.MINUTE_MS:
            raise bn.DataError(f"{label} K 线：应该从 {start} 到 {end}，实际是 {t[0]} 到 {t[-1]}")
        f = load_months(root, "funding", symbol, (first, last))
        f = f.filter(pl.col("calc_time_ms").is_between(listed_ms, cut))
        funding.append(bn.build_funding([f], marks, price_exp, f"{label} 资金费"))
        # 反过来也要对：接口有、文件里没有，等于少收了钱
        t = bn.snap_funding_time(marks["calc_time_ms"].to_numpy(), f"{label}（标记价格）")
        paid = int(((t >= start) & ((t <= cut) if end == cut else (t < end))).sum())
        if paid != len(f):
            raise bn.DataError(f"{label} 资金费：文件里 {len(f)} 次，接口给了 {paid} 次")
    out = root / "col/binance_um" / symbol
    for name, parts in (("bars", bars), ("funding", funding)):
        write_dataset(out / name, {c: np.concatenate([p[c] for p in parts]) for c in parts[0]})
    return {"bars": sum(len(b["close"]) for b in bars), "funding": sum(len(f["rate"]) for f in funding), "marks_from_index": filled, "lowest": min(int(b["low"].min()) for b in bars)}  # fmt: skip


def quietest_month(root: Path, symbol: str, member_months: list[str], lockbox: str, cut: int | None) -> float:  # fmt: skip
    """入选期间最冷清的月份，平均每天的成交额。只看锁箱之前的月份：
    锁箱期的成交额写进滑点，训练段的回测结果就带上了未来的消息。"""
    before = [m for m in member_months if m < lockbox] or member_months
    out = []
    for m in before:
        df = pl.read_parquet(bn.lake_path(root, "klines_1m", symbol, m), columns=["open_time_ms", "quote_volume_f"])  # fmt: skip
        df = df.filter(pl.col("open_time_ms") < cut) if cut else df
        out.append(df["quote_volume_f"].sum() / (len(df) / 1440))
    return min(out)


def stock_months(client: httpx.Client, last: str) -> dict[str, list[str]]:
    """登记过编号的股票合约，各自从上线那个月到 last。"""
    info = bn.rest(client, f"{bn.REST}/exchangeInfo", {}).raise_for_status().json()
    listed = {s["symbol"]: s.get("onboardDate") for s in info["symbols"]}
    ids = json.loads((REPO / "config/instruments.json").read_text())["binance_um"]
    stocks = [s for s in ids if ("binance_um", s) in identity.load()]
    if gone := [s for s in stocks if not listed.get(s)]:
        raise bn.DataError(f"exchangeInfo 里没有 {'、'.join(gone)}，可能下架了")
    return {s: bn.months(f"{datetime.fromtimestamp(listed[s] / 1000, UTC):%Y-%m}", last) for s in stocks}  # fmt: skip


def main(root: Path, only: list[str] | None = None, *, dry_run: bool = False, prune: bool = False, stocks_to: str | None = None) -> None:  # fmt: skip
    """stocks_to 不为空就处理股票合约，取到那个月；否则处理名单里的币。"""
    try:
        with httpx.Client(timeout=120, follow_redirects=True) as client:
            if stocks_to:
                members = stock_months(client, stocks_to)
            else:
                members = json.loads((REPO / "config/universe.json").read_text())["members"]
                members = {s: m for s, m in members.items() if s not in bn.COMPLETE}
            if only:
                if unknown := set(only) - members.keys():
                    sys.exit(f"名单里没有 {'、'.join(sorted(unknown))}")
                members = {s: members[s] for s in only}
            if dry_run:
                list_files(client, root, members)
            else:
                run(client, root, members, prune)
    except (bn.RateLimited, bn.DataError) as e:
        sys.exit(str(e))


def run(client: httpx.Client, root: Path, members: dict[str, list[str]], prune: bool) -> None:
    ids = json.loads((REPO / "config/instruments.json").read_text())["binance_um"]
    lockbox = json.loads((REPO / "config/research.json").read_text())["lockbox_start"][:7]
    latest = json.loads((REPO / "config/universe.json").read_text())["rule"]["last"]
    info = bn.rest(client, f"{bn.REST}/exchangeInfo", {}).raise_for_status().json()
    root.mkdir(parents=True, exist_ok=True)
    (root / "exchangeInfo.json").write_text(json.dumps(info))
    extra = json.loads(Path(__file__).with_name("delisted.json").read_text())["symbols"]
    info["symbols"] += [s for s in extra if s["symbol"] not in {x["symbol"] for x in info["symbols"]}]  # fmt: skip
    entries, bad = [], {}
    for i, (symbol, span) in enumerate(members.items(), 1):
        try:
            if symbol not in ids:
                raise bn.DataError(f"config/instruments.json 里没有给 {symbol} 分配编号")
            entry = bn.refdata_from_exchange_info(info, {symbol: ids[symbol]}, "0.0002", "0.0005", "0")["instruments"][0]  # fmt: skip
            rule = next(s for s in info["symbols"] if s["symbol"] == symbol)
            cut, stock = rule.get("deliveryDate"), "figi" in entry
            spans = segments(span)
            download(client, root, wanted(root, {symbol: span}))
            settle(client, root, symbol, spans)
            done = convert(root, symbol, spans, entry["price_exp"], cut, rule["onboardDate"] if stock else 0)  # fmt: skip
            if not stock:  # 股票合约不按名单进出，一直都能交易
                entry["members"] = member_ns(spans, latest, cut or NEVER_MS)
            entry["slippage"] = slippage_for(quietest_month(root, symbol, span, lockbox, cut))
        except (bn.DataError, httpx.HTTPError, pl.exceptions.PolarsError) as e:
            # 一直连不上、4xx、内容解析不了，都只算这一个币的。限频不在里面，它要整个停下
            bad[symbol] = str(e) if isinstance(e, bn.DataError) else f"{type(e).__name__}：{e}"
            shutil.rmtree(root / "col/binance_um" / symbol, ignore_errors=True)  # 不留半份数据
            print(f"[{i}/{len(members)}] {symbol} 排除：{e}", flush=True)
            continue
        entries.append(entry)
        # 每个币做完就写：中断了也不会有「数据在、品种信息不在」的币
        bn.save_refdata(root, [entry, *bn.kept_refdata(root, lambda s: s != symbol)])  # noqa: B023
        if prune:
            for kind in KINDS:
                shutil.rmtree(root / "raw/binance_um" / kind / symbol, ignore_errors=True)
        tick = int(Decimal(entry["tick"]).scaleb(entry["price_exp"]))
        if (share := tick / done["lowest"]) > TICK_LIMIT:
            print(f"  提醒：{symbol} 价格最低的时候一个 tick 占 {share:.1%}，那时下的单会被风控按「偏离标记价太远」拦下，连着 10 次策略就停了")  # fmt: skip
        print(f"[{i}/{len(members)}] {symbol} {done}，滑点 {entry['slippage']}", flush=True)
    if bad:
        bn.save_refdata(root, bn.kept_refdata(root, lambda s: s not in bad), "binance_um")
        sys.exit(f"{len(entries)} 个完成，{len(bad)} 个排除：\n" + "\n".join(f"  {s}：{why}" for s, why in bad.items()))  # fmt: skip
    print(f"{len(entries)} 个全部完成")
