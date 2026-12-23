"""真实事件的小夹具，和研究侧 bars.py 对它的计算结果。C++ 的结果要和这里逐字段相等。

    export PYTHONPATH=.   # 在仓库根目录跑，要用到 research
    uv run python libs/venues/uniswap_v3/test/gen_bars.py fetch 起始块 结束块   # 联网，重新取夹具
    uv run python libs/venues/uniswap_v3/test/gen_bars.py                      # 离线，按夹具重算期望值

fetch 写 events.json（原始日志和这些块的区块头，只留用得到的字段）。第二条命令把它交给
research.chain.univ3.decode 和 research.chain.bars.build_bars，也就是回测用的那份代码，写出 bars.txt。
"""

import json
import sys
import tempfile
from decimal import ROUND_HALF_UP, Decimal
from pathlib import Path

import httpx
import polars as pl

from research.chain import bars, univ3

HERE = Path(__file__).parent
URL = "https://arb1.arbitrum.io/rpc"  # 日志里的区块时间恒为 0，时间从区块头取
LOG = ("address", "topics", "data", "blockNumber", "transactionHash", "logIndex", "removed")
HEADER = ("number", "hash", "timestamp", "baseFeePerGas")


def fetch(first: int, last: int) -> None:
    with httpx.Client(timeout=60) as client:
        query = {
            "address": univ3.POOL,
            "topics": [list(univ3.TOPICS)],
            "fromBlock": hex(first),
            "toBlock": hex(last),
        }
        logs = univ3.post(client, URL, [("eth_getLogs", [query])], 0.5)[0]
        blocks = sorted({int(x["blockNumber"], 16) for x in logs} | {first, last})
        headers = []
        for i in range(0, len(blocks), 50):
            calls = [("eth_getBlockByNumber", [hex(b), False]) for b in blocks[i : i + 50]]
            headers += univ3.post(client, URL, calls, 0.5)
    doc = {
        "logs": [{k: x[k] for k in LOG} for x in logs],
        "headers": [{k: h[k] for k in HEADER} for h in headers],
    }
    (HERE / "events.json").write_text(json.dumps(doc, indent=0) + "\n")
    print(f"{len(logs)} 条日志，{len(headers)} 个区块头")


def expected() -> list[str]:
    doc = json.loads((HERE / "events.json").read_text())
    times = {h["number"]: h["timestamp"] for h in doc["headers"]}
    rows = [univ3.decode(x | {"blockTimestamp": times[x["blockNumber"]]}) for x in doc["logs"]]
    by_block = {int(h["number"], 16): h for h in doc["headers"]}
    with tempfile.TemporaryDirectory() as tmp:
        lake, gas = Path(tmp) / "lake", Path(tmp) / "gas"
        lake.mkdir()
        pl.DataFrame(rows, schema=univ3.SCHEMA).write_parquet(lake / "0.parquet")
        bars.fetch_gas(lake, gas, lambda blocks: [by_block[b] for b in blocks])
        out = bars.build_bars(lake, gas)
    # 消息里的成交量是 4 位小数的整数，列文件里是浮点
    volume = [
        int(Decimal(v).scaleb(4).to_integral_value(ROUND_HALF_UP)) for v in out["volume"].tolist()
    ]
    columns = [out[k].tolist() for k in ("open_time_ns", "open", "high", "low", "close")]
    columns += [volume, [v.hex() for v in out["liquidity"].tolist()], out["gas_price_wei"].tolist()]
    return [" ".join(map(str, row)) for row in zip(*columns, strict=True)]


if __name__ == "__main__":
    if sys.argv[1:2] == ["fetch"]:
        fetch(int(sys.argv[2]), int(sys.argv[3]))
    lines = expected()
    (HERE / "bars.txt").write_text("\n".join(lines) + "\n")
    print(f"{len(lines)} 根 K 线")
