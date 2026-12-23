"""Uniswap v3 池子事件 → 1 分钟 K 线（回测用的列文件）。

    python -m research.chain.bars gas       # 给每个有事件的分钟取一次 gas 价，断点续拉
    python -m research.chain.bars refdata   # 把这个池子写进 data/refdata.json
    python -m research.chain.bars convert   # 离线，事件 + gas 价 → data/col/uniswap_v3_arb/WETHUSDC_500/bars

和交易所的 K 线有一处不同：池内价格是合约里的状态，没人交易就不变。所以每分钟的开盘价就是上一分钟的
收盘价，没有交易的分钟也有 K 线。列比交易所的多两个：收盘时的区间内流动性和 gas 价。
"""

import argparse
import json
from collections.abc import Callable
from pathlib import Path

import httpx
import numpy as np
import polars as pl

from research.chain import univ3
from research.data.binance import DataError, check_minutes, save_refdata
from research.data.colfile import write_dataset

HEADER_URL = "https://arbitrum-one.public.blastapi.io"  # 能一批取很多旧块的区块头
HEADER_BATCH, HEADER_PAUSE_S = 100, 1.5  # 实测持续只给每秒约 60 个
PRICE_EXP = 4  # 1 WETH 值多少 USDC，保留 4 位小数；数量也是 4 位，加起来不超过 8
QTY_EXP = 4
LOT_WEI = 10 ** (18 - QTY_EXP)
_SCALE = 10 ** (18 - 6 + PRICE_EXP)  # WETH 18 位小数，USDC 6 位

GetHeaders = Callable[[list[int]], list[dict]]


def price_fixed(sqrt_price_x96: int) -> int:
    """(sqrtPriceX96 / 2^96)^2 换成定点价格。全程大整数，只在最后取一次最近值。"""
    return (sqrt_price_x96 * sqrt_price_x96 * _SCALE + (1 << 191)) >> 192


def volume(wei: int) -> float:
    """成交量先四舍五入到 4 位小数，再变成浮点。实盘的网关就是这么取整的（uniswap_v3/src/feed.cpp），

    这里多留几位的话，用到成交量的策略在回测和实盘里看到的就不是同一个数，对齐测试过不了。
    """
    return (2 * wei + LOT_WEI) // (2 * LOT_WEI) / 10**QTY_EXP


# ---- gas 价 ----


def http_headers(client: httpx.Client, url: str = HEADER_URL) -> GetHeaders:
    def get(blocks: list[int]) -> list[dict]:
        out = []
        for i in range(0, len(blocks), HEADER_BATCH):
            part = blocks[i : i + HEADER_BATCH]
            calls = [("eth_getBlockByNumber", [hex(b), False]) for b in part]
            out += univ3.post(client, url, calls, HEADER_PAUSE_S)
        return out

    return get


def fetch_gas(lake: Path, gas: Path, get_headers: GetHeaders) -> int:
    """每段事件对应一个 gas 文件：每个有事件的分钟取最后一个块的 baseFee。返回新取的段数。"""
    gas.mkdir(parents=True, exist_ok=True)
    done = 0
    for first in univ3.chunks(lake):
        path = gas / f"{first}.parquet"
        if path.exists():
            continue
        last = (
            pl.read_parquet(lake / f"{first}.parquet", columns=["block", "time_s"])
            .group_by(pl.col("time_s") // 60, maintain_order=True)
            .agg(pl.col("block").last(), pl.col("time_s").last().alias("t"))
        )
        blocks = last["block"].to_list()
        headers = get_headers(blocks)
        for block, t, h in zip(blocks, last["t"].to_list(), headers, strict=True):
            # 区块头来自另一个节点，正好交叉核对事件里的时间
            if int(h["number"], 16) != block or int(h["timestamp"], 16) != t:
                raise DataError(f"块 {block}：区块头和事件的时间对不上")
        fees = [int(h["baseFeePerGas"], 16) for h in headers]
        df = pl.DataFrame(
            {"block": blocks, "time_s": last["t"], "base_fee_wei": fees},
            schema={"block": pl.Int64, "time_s": pl.Int64, "base_fee_wei": pl.Int64},
        )
        tmp = path.with_suffix(".part")
        df.write_parquet(tmp)
        tmp.rename(path)
        done += 1
        if done % 50 == 0:
            print(f"gas 价已取 {done} 段，到块 {first + univ3.CHUNK - 1}", flush=True)
    return done


# ---- K 线 ----


def build_bars(lake: Path, gas: Path) -> dict[str, np.ndarray]:
    """第一笔交易之后的第一个整分钟开始，到最后一条事件的前一分钟为止（最后一分钟可能不完整）。"""
    starts = univ3.chunks(lake)
    if not starts:
        raise DataError("还没有事件数据")
    if starts != list(range(starts[0], starts[-1] + 1, univ3.CHUNK)):
        raise DataError("事件数据中间缺块，先补齐")
    missing = set(starts) - set(univ3.chunks(gas))
    if missing:
        raise DataError(f"{len(missing)} 段还没有 gas 价，先跑 gas")

    out: dict[str, list] = {
        k: []
        for k in ("minute", "open", "high", "low", "close", "volume", "liquidity", "gas_price_wei")
    }
    state: univ3.State | None = None
    minute = -1  # 正在累计的分钟
    skip_first = True  # 第一笔交易所在的分钟不完整
    o = h = lo = traded = fee = 0
    fees: dict[int, int] = {}
    for first in starts:
        for t, f in (
            pl.read_parquet(gas / f"{first}.parquet").select("time_s", "base_fee_wei").rows()
        ):
            fees[t // 60] = f  # 跨两段的那一分钟，后一段的覆盖前一段的
        for row in pl.read_parquet(lake / f"{first}.parquet").iter_rows(named=True):
            now = row["time_s"] // 60
            if state is None:
                state = univ3.next_state(state, row)
                if state is not None:
                    minute = now
                    o = h = lo = state[0]
                continue
            if now < minute:
                raise DataError(f"块 {row['block']}：时间倒退")
            while minute < now:
                fee = fees.pop(minute, fee)
                if not skip_first:
                    values = (minute, o, h, lo, state[0], traded, state[1], fee)
                    for column, v in zip(out.values(), values, strict=True):
                        column.append(v)
                skip_first = False
                minute += 1
                o = h = lo = state[0]
                traded = 0
            state = univ3.next_state(state, row)
            if row["kind"] == "swap":
                h, lo = max(h, state[0]), min(lo, state[0])
                traded += abs(int(row["amount0"]))

    minutes = np.array(out["minute"], dtype=np.int64)
    check_minutes(minutes * 60_000, univ3.NAME)
    prices = {
        k: np.array([price_fixed(p) for p in out[k]], dtype=np.int64)
        for k in ("open", "high", "low", "close")
    }
    return {
        "open_time_ns": minutes * 60_000_000_000,
        **prices,
        "volume": np.array([volume(v) for v in out["volume"]], dtype=np.float64),
        # 流动性会超过 int64 的上限（实测到过 1.0e19），用浮点存，相对误差不超过 2^-53
        "liquidity": np.array([float(v) for v in out["liquidity"]], dtype=np.float64),
        "gas_price_wei": np.array(out["gas_price_wei"], dtype=np.int64),
    }


def refdata_entry(instrument_id: int) -> dict:
    """成交模型要的参数。gas 实测一笔约 21 万，按 30 万算；单笔冲击上限 10 个基点。"""
    return {
        "id": instrument_id, "venue": "uniswap_v3_arb", "kind": "spot", "symbol": univ3.NAME,
        "price_exp": PRICE_EXP, "qty_exp": QTY_EXP, "tick": "0.0001", "lot": "0.0001", "min_notional": "1",
        "maker_fee": "0", "taker_fee": f"{univ3.FEE / 1e6:g}", "slippage": "0",
        "pool": {"base_decimals": 18, "quote_decimals": 6, "gas_units": 300_000, "max_impact": "0.001"},
    }  # fmt: skip


def main(argv: list[str] | None = None) -> None:
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("command", choices=["gas", "convert", "refdata"])
    p.add_argument("--root", type=Path, default=Path("data"))
    p.add_argument("--node-file", type=Path, help="gas 用的节点，不给就用公共节点。格式同 univ3")
    args = p.parse_args(argv)
    lake = args.root / "lake" / "uniswap_v3_arb" / univ3.NAME
    gas = args.root / "lake" / "uniswap_v3_arb" / f"{univ3.NAME}_gas"
    if args.command == "gas":
        with univ3.needs_node(), httpx.Client(timeout=60) as client:
            get = http_headers(client, univ3.node_url(args.node_file, HEADER_URL))
            print(f"新取 {fetch_gas(lake, gas, get)} 段")
        return
    if args.command == "refdata":
        ids = json.loads(Path("config/instruments.json").read_text())
        save_refdata(args.root, [refdata_entry(ids["uniswap_v3_arb"][univ3.NAME])])
        return
    bars = build_bars(lake, gas)
    write_dataset(args.root / "col" / "uniswap_v3_arb" / univ3.NAME / "bars", bars)
    print(f"{len(bars['open_time_ns'])} 根 1 分钟 K 线")


if __name__ == "__main__":
    main()
