"""Arbitrum 上 Uniswap v3 池子的事件索引器：公共节点 eth_getLogs → Parquet，断点续拉，自检。

    python -m research.chain.univ3 index --from-block 280000000   # 拉到链头附近为止，中断了重跑就接着拉
    python -m research.chain.univ3 check                          # 离线自检。有问题退出码 3

带密钥的节点用 --node-file 给，文件里写 {"nodes": ["https://…"]}，权限 600。节点不让用时退出码 2。

目录（在 data/ 下，不进仓库）：
    data/lake/uniswap_v3_arb/WETHUSDC_500/<起始块>.parquet        每个文件正好 5 万个块

一个文件就是一段拉完的块：文件在，这一段就完整。所以不需要另外记进度。
金额、价格、流动性都存成十进制字符串（最长 256 位，没有合适的整数列类型）。
"""

import argparse
import json
import os
import re
import stat
import sys
import time
from collections import Counter
from collections.abc import Callable, Iterable, Iterator
from contextlib import contextmanager
from dataclasses import dataclass, field
from pathlib import Path

import httpx
import polars as pl

from research.chain import v3math

# 官方公共节点（arb1.arbitrum.io）的日志里 blockTimestamp 恒为 0，不能用；这个网关给的是真实时间。
# 事件内容和官方节点抽查过 4 段、1.5 万条，逐条相同。
# 2026-12-24 实测：不带密钥时它回 429，说公共访问暂时受限、要用密钥。拿到密钥后写进节点文件。
URL = "https://arbitrum.gateway.tenderly.co"
POOL = "0xC6962004f452bE9203591991D15f6b388e09E8D0"  # token0 WETH，token1 USDC
FEE = 500  # 0.05%
TICK_SPACING = 10
NAME = "WETHUSDC_500"
CHUNK = 50_000  # 不带密钥时一次最多 68,000 块
HEAD_LAG = 1_200  # 只处理落后链头约 5 分钟的块，不追最新，避开回滚
PAUSE_S = 0.5  # 单线程、每次之间歇一下，实测连续拉不会被限流

TOPICS = {
    "0xc42079f94a6350d7e6235f29174924f928cc2ac818eb64fed8004e115fbcca67": "swap",
    "0x7a53080ba414158be7ec69b987b5fb7d07dee101fe85488f0853ae16239d0bde": "mint",
    "0x0c396cd989a39f4459b5fa1aed6a9a8dcdbc45908acfd67e028cd568da98982c": "burn",
}
SCHEMA = {
    "block": pl.Int64, "log_index": pl.Int32, "time_s": pl.Int64, "kind": pl.String,
    # swap：池子收进为正、付出为负；liquidity 是成交后的区间内流动性
    # mint / burn：liquidity 是增减的量，tick_lower / tick_upper 是区间
    "amount0": pl.String, "amount1": pl.String, "liquidity": pl.String,
    "sqrt_price_x96": pl.String, "tick": pl.Int32, "tick_lower": pl.Int32, "tick_upper": pl.Int32,
}  # fmt: skip

Rpc = Callable[[str, list], object]


# 各节点的说法不一样：前一个是 arb1.arbitrum.io，后一个是现在用的网关
TOO_MANY = ("exceeds limit", "returned more than")


def quota_wait_s(headers: httpx.Headers) -> float:
    """网关每天只给 1 GB 流量。用完时它在响应头里说几点恢复；返回还要等多少秒，没用完返回 0。"""
    if headers.get("x-tdly-egress-remaining") != "0":
        return 0
    wait = int(headers["x-tdly-egress-reset-timestamp"]) / 1000 - time.time()
    return min(max(wait, 60), 25 * 3600)


class NodeRefused(Exception):
    """节点用不了：要密钥、密钥不对，或者节点文件写错了。再试多少次都一样，要人来处理。退出码 2。"""


def node_url(path: Path | None, default: str) -> str:
    """节点地址，给了文件就用文件里的。地址里常带着密钥，所以不从命令行收，报错也不带文件内容。

    格式和 trader 的节点文件一样，只是这里正好要一个。
    """
    if path is None:
        return default
    try:  # 打开以后再查，查的和读的一定是同一个文件。O_NONBLOCK 是怕指到一个管道，打开时就卡住
        fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    except OSError as e:
        raise NodeRefused(f"节点文件 {path} 打不开：{e.strerror}") from None
    with open(fd) as f:
        info = os.fstat(fd)
        if not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid() or info.st_mode & 0o077:
            raise NodeRefused(f"{path} 必须是自己的普通文件，而且只有自己能读（权限 600）")
        try:
            [url] = json.load(f)["nodes"]
        except (ValueError, KeyError, TypeError):
            raise NodeRefused(f'{path} 要写成 {{"nodes": ["https://…"]}}，正好一个地址') from None
    if not isinstance(url, str) or not url.startswith(("https://", "http://127.0.0.1:")):
        raise NodeRefused(f"{path} 里的地址要用 https，否则密钥是明文传的")
    return url


def _hide(text: str, url: str) -> str:
    """节点的报错里可能带着请求的地址。把域名后面的每一截都遮掉：密钥可能在路径里，也可能在参数里。"""
    for part in re.split(r"[/?&=]", url.split("://", 1)[1])[1:]:
        if len(part) >= 8:  # 短的是 v2、rpc 这类，不是密钥
            text = text.replace(part, "***")
    return text[:300]


class TooManyLogs(Exception):
    """这一段的事件超过节点一次能给的数量，要拆小。"""


def post(client: httpx.Client, url: str, calls: list[tuple[str, list]], pause_s: float) -> list:
    """发一个或一批请求，按顺序返回各自的结果。限流、断网、节点报错都退避重试，只重发没成功的。

    节点说要密钥、或者密钥不对的，马上停。报错里只写域名，不写完整地址。
    """
    host = httpx.URL(url).host
    pending = [
        {"jsonrpc": "2.0", "id": i, "method": m, "params": params}
        for i, (m, params) in enumerate(calls)
    ]
    results: dict[int, object] = {}
    why = ""
    failures = 0  # 连续几次毫无进展
    while pending:
        try:
            r = client.post(url, json=pending if len(calls) > 1 else pending[0])
            if r.status_code == 429 and (wait := quota_wait_s(r.headers)):
                print(f"今天的流量用完了，等 {wait / 3600:.1f} 小时后继续", flush=True)
                time.sleep(wait)
                continue
            if r.status_code != 200:
                why = f"HTTP {r.status_code} {_hide(r.text, url)}"
                # 有的网关不带密钥时回 429 而不是 401，要看正文才知道等下去没有用
                if r.status_code in (401, 403) or "access key" in r.text.lower():
                    raise NodeRefused(f"{host} 不让用：{why}。要换一个能用的密钥，写进节点文件")
                if r.status_code != 429 and r.status_code < 500:
                    raise RuntimeError(f"{host} 拒绝了请求：{why}")
            else:
                body = r.json()
                for x in body if isinstance(body, list) else [body]:
                    if "error" not in x:
                        results[x["id"]] = x["result"]
                        continue
                    why = _hide(str(x["error"]), url)
                    if any(text in why for text in TOO_MANY):
                        raise TooManyLogs(why)
        except httpx.TransportError as e:
            why = _hide(repr(e), url)
        left = [q for q in pending if q["id"] not in results]
        failures = 0 if len(left) < len(pending) else failures + 1
        if failures == 8:
            raise RuntimeError(f"{host} 的 {calls[0][0]} 重试 8 次仍然失败：{why}")
        time.sleep(min(5 * 2**failures, 300) if failures else pause_s)
        pending = left
    return [results[i] for i in range(len(calls))]


def http_rpc(client: httpx.Client, pause_s: float = PAUSE_S, url: str = URL) -> Rpc:
    return lambda method, params: post(client, url, [(method, params)], pause_s)[0]


# ---- 解码 ----


def _words(data: str) -> list[int]:
    body = data[2:]
    return [int(body[i : i + 64], 16) for i in range(0, len(body), 64)]


def _signed(x: int) -> int:
    return x - (1 << 256) if x >> 255 else x


def decode(log: dict) -> dict:
    """一条原始日志 → 一行。字段顺序见 v3-core 的 IUniswapV3PoolEvents。"""
    if log.get("removed"):
        raise ValueError(f"节点返回了被回滚的日志：{log['blockNumber']}")
    time_s = int(log["blockTimestamp"], 16)
    if time_s == 0:
        raise ValueError(f"节点没有给出区块时间：{log['blockNumber']}")
    kind = TOPICS[log["topics"][0]]
    w = _words(log["data"])
    row = dict.fromkeys(SCHEMA)
    row |= {
        "block": int(log["blockNumber"], 16),
        "log_index": int(log["logIndex"], 16),
        "time_s": time_s,
        "kind": kind,
    }
    if kind == "swap":
        amount0, amount1, sqrt_price, liquidity, tick = w
        row |= {
            "amount0": str(_signed(amount0)),
            "amount1": str(_signed(amount1)),
            "sqrt_price_x96": str(sqrt_price),
            "liquidity": str(liquidity),
            "tick": _signed(tick),
        }
        return row
    # mint 的 data 比 burn 多一个 sender 在最前面
    liquidity, amount0, amount1 = w[1:] if kind == "mint" else w
    lower, upper = (_signed(int(t, 16)) for t in log["topics"][2:4])
    row |= {
        "amount0": str(amount0),
        "amount1": str(amount1),
        "liquidity": str(liquidity),
        "tick_lower": lower,
        "tick_upper": upper,
    }
    return row


# ---- 拉取 ----


def fetch(rpc: Rpc, first: int, last: int) -> list[dict]:
    """[first, last] 内的全部事件。超过节点上限就对半拆。"""
    query = {
        "address": POOL,
        "topics": [list(TOPICS)],
        "fromBlock": hex(first),
        "toBlock": hex(last),
    }
    try:
        return [decode(log) for log in rpc("eth_getLogs", [query])]
    except TooManyLogs:
        if first == last:
            raise
        mid = (first + last) // 2
        return fetch(rpc, first, mid) + fetch(rpc, mid + 1, last)


def index(lake: Path, rpc: Rpc, from_block: int, log: Callable[[str], None] = print) -> int:
    """从 from_block 所在的那一段拉到链头附近，已有的段跳过。返回新拉的段数。"""
    lake.mkdir(parents=True, exist_ok=True)
    safe_head = int(rpc("eth_blockNumber", []), 16) - HEAD_LAG
    done = 0
    for first in range(from_block // CHUNK * CHUNK, safe_head - CHUNK + 2, CHUNK):
        path = lake / f"{first}.parquet"
        if path.exists():
            continue
        rows = sorted(
            fetch(rpc, first, first + CHUNK - 1), key=lambda r: (r["block"], r["log_index"])
        )
        tmp = path.with_suffix(".part")
        pl.DataFrame(rows, schema=SCHEMA).write_parquet(tmp)
        tmp.rename(path)  # 写完再改名：文件在，就一定是完整的一段
        done += 1
        if done % 50 == 0:
            log(
                f"已拉 {done} 段，到块 {first + CHUNK - 1}，离安全链头还有 {safe_head - first - CHUNK + 1} 块"
            )
    return done


# ---- 自检 ----


@dataclass
class Report:
    counts: Counter = field(default_factory=Counter)
    problems: list[str] = field(default_factory=list)


def classify(p: int, liquidity: int, tick: int, row: dict) -> str:
    """用上一笔结束时的状态重算这一笔，看它属于哪一种。对不上又没有解释的返回 unexplained。"""
    a0, a1 = int(row["amount0"]), int(row["amount1"])
    q, after = int(row["sqrt_price_x96"]), int(row["liquidity"])
    zero_for_one = q < p if q != p else a0 > 0
    amount_in, amount_out = (a0, -a1) if zero_for_one else (a1, -a0)
    if liquidity == after and liquidity > 0 and amount_in >= 0 and amount_out >= 0:
        if v3math.swap_exact_in(p, liquidity, amount_in, zero_for_one, FEE) == (q, amount_out):
            return "exact_in"
        try:
            if v3math.swap_exact_out(p, liquidity, amount_out, zero_for_one, FEE) == (q, amount_in):
                return "exact_out"
        except ValueError:
            pass
        if (
            v3math.amount_in_for_move(p, q, liquidity, FEE) == amount_in
            and v3math.amount_out_for_move(p, q, liquidity) == amount_out
        ):
            return "price_limit"  # 走到调用方给的限价就停了
    # 流动性只在 tick 间隔的整数倍上变。没越过边界流动性却变了，就是漏了 mint 或 burn
    if liquidity != after and tick // TICK_SPACING != row["tick"] // TICK_SPACING:
        return "crossed_tick"
    # 合约每次最多在 256 个 tick 间隔里找下一个点，跨过这个边界会拆成两步，取整多一次
    word = 256 * TICK_SPACING
    if liquidity == after and tick // word != row["tick"] // word:
        return "crossed_word"
    if (
        liquidity == after
        and liquidity > 0
        and _split_at_a_tick(p, q, liquidity, tick, row["tick"], amount_in, amount_out)
    ):
        return "crossed_net_zero"
    return "unexplained"


def _split_at_a_tick(
    p: int, q: int, liquidity: int, tick: int, tick_after: int, amount_in: int, amount_out: int
) -> bool:
    """越过一个「有人结束、有人开始，正好抵消」的价位：流动性不变，但合约在那里拆成两步算，
    取整多一次。在途经的每个价位上试着拆开重算，要逐位相等才算。"""
    lo, hi = sorted((tick, tick_after))
    for t in range((lo // TICK_SPACING + 1) * TICK_SPACING, hi + 1, TICK_SPACING):
        mid = v3math.price_at_tick(t)
        if not min(p, q) < mid < max(p, q):
            continue
        rest_in = amount_in - v3math.amount_in_for_move(p, mid, liquidity, FEE)
        rest_out = amount_out - v3math.amount_out_for_move(p, mid, liquidity)
        if rest_in < 0 or rest_out < 0:
            continue
        down = q < p
        if v3math.swap_exact_in(mid, liquidity, rest_in, down, FEE) == (q, rest_out):
            return True
        try:
            if v3math.swap_exact_out(mid, liquidity, rest_out, down, FEE) == (q, rest_in):
                return True
        except ValueError:
            pass
    return False


State = tuple[int, int, int]  # 价格（sqrtPriceX96）、区间内流动性、tick


def next_state(state: State | None, row: dict) -> State | None:
    """一条事件之后池子的状态。第一笔 swap 之前状态未知，是 None。"""
    if row["kind"] == "swap":
        return int(row["sqrt_price_x96"]), int(row["liquidity"]), row["tick"]
    if state is None or not row["tick_lower"] <= state[2] < row["tick_upper"]:
        return state
    sign = 1 if row["kind"] == "mint" else -1
    return state[0], state[1] + sign * int(row["liquidity"]), state[2]


def check_events(rows: Iterable[dict], report: Report) -> None:
    """按链上顺序走一遍事件：池内价格只会被 swap 改变，区间内流动性只会被 swap、mint、burn 改变。"""
    state: State | None = None
    last = (-1, -1)
    last_time = 0
    for row in rows:
        here = (row["block"], row["log_index"])
        if here <= last:
            report.problems.append(f"块 {here[0]} 日志 {here[1]}：重复或乱序")
        if row["time_s"] < last_time:
            report.problems.append(f"块 {here[0]}：时间倒退")
        last, last_time = here, row["time_s"]
        if row["kind"] != "swap":
            report.counts[row["kind"]] += 1
        elif state is None:
            report.counts["first"] += 1
        else:
            kind = classify(*state, row)
            report.counts[kind] += 1
            if kind == "unexplained":
                report.problems.append(f"块 {here[0]} 日志 {here[1]}：和上一笔的状态对不上")
        state = next_state(state, row)


def chunks(lake: Path) -> list[int]:
    return sorted(int(p.stem) for p in lake.glob("*.parquet"))


def check(lake: Path) -> Report:
    report = Report()
    starts = chunks(lake)
    if not starts:
        report.problems.append("还没有数据")
        return report
    for a, b in zip(starts, starts[1:], strict=False):
        if b != a + CHUNK:
            report.problems.append(f"缺块 {a + CHUNK} 到 {b - 1}")
    check_events(
        (
            row
            for s in starts
            for row in pl.read_parquet(lake / f"{s}.parquet").iter_rows(named=True)
        ),
        report,
    )
    return report


@contextmanager
def needs_node() -> Iterator[None]:
    """节点用不了时用退出码 2 退出，一句话说清楚。和别的出错分开：systemd 靠它不再反复拉起。"""
    try:
        yield
    except NodeRefused as e:
        print(e, file=sys.stderr)
        sys.exit(2)


def main(argv: list[str] | None = None) -> None:
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("command", choices=["index", "check"])
    p.add_argument("--root", type=Path, default=Path("data"))
    p.add_argument("--from-block", type=int)
    p.add_argument("--node-file", type=Path, help="带密钥的节点地址，不给就用公共网关")
    args = p.parse_args(argv)
    lake = args.root / "lake" / "uniswap_v3_arb" / NAME
    if args.command == "index":
        if args.from_block is None:
            p.error("index 要给 --from-block")
        with needs_node(), httpx.Client(timeout=120) as client:
            rpc = http_rpc(client, url=node_url(args.node_file, URL))
            n = index(lake, rpc, args.from_block, lambda s: print(s, flush=True))
            print(f"新拉 {n} 段")
        return
    report = check(lake)
    swaps = sum(n for k, n in report.counts.items() if k not in ("mint", "burn"))
    for kind, n in report.counts.most_common():
        print(
            f"{kind:12s} {n:>10,}" + (f"  {n / swaps:.3%}" if kind not in ("mint", "burn") else "")
        )
    for line in report.problems[:50]:
        print(line)
    if report.problems:
        print(f"共 {len(report.problems)} 个问题")
        sys.exit(3)
    print("自检通过")


if __name__ == "__main__":
    main()
