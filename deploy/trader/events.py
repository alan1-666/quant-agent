"""trader 的 /metrics 里没有、但是要告警的两样东西，补成指标。由 quant-events.timer 每分钟跑一次，只用标准库。

    python3 events.py /var/lib/quant/results http://127.0.0.1:8088/state /run/quant-events/quant.prom

  quant_events_recent{kind,scope}                       最近 10 分钟每种事件有几条。事件只写进结果文件
  quant_circuit_latched{account,strategy,scope,reason}  账户被哪一级锁住、为什么。1 只许减仓，2 停机，3 平仓

写成 node exporter 认的文本文件。不记进度：每次都重新数，重启、清理旧文件都不影响。
不经过数据库，库断了告警照常。
"""

import json
import sys
import time
import urllib.request
from collections import Counter
from pathlib import Path

WINDOW = 600
LEVELS = {"reduce_only": 1, "halted": 2, "flatten": 3}


def recent(results: Path, now: float) -> Counter:
    seen: Counter = Counter()
    for path in results.glob("*.jsonl"):
        if path.stat().st_mtime < now - WINDOW:
            continue
        for line in path.read_bytes().split(b"\n")[:-1]:  # 最后一截还没写完，或者是空的
            row = json.loads(line)
            if row["t"] == "event" and row["ts_ns"] > (now - WINDOW) * 1e9:
                seen[row["kind"], row["scope"]] += 1
    return seen


def latched(state: dict) -> dict[tuple, int]:
    """/metrics 里的 quant_trader_circuit 是几级合起来的，自动的也算在里面。每次重启，账户都要自动
    只许减仓一阵，等策略给出第一个目标；这时候策略崩了、或者重启前就亏过了头，从那个指标上看不出来。
    """
    out = {}
    for a in state["accounts"]:
        account, strategy = a["account_id"], a["strategy_id"]
        mine = {"all", f"venue:{a['venue']}", f"account:{account}", f"strategy:{strategy}"}
        for c in state["circuits"]:
            if c["scope"] in mine and c["latched"] != "active":
                out[account, strategy, c["scope"], c["reason"]] = LEVELS[c["latched"]]
    return out


def lines(name: str, labels: tuple[str, ...], values: dict[tuple, int]) -> str:
    out = f"# TYPE {name} gauge\n"
    for key, value in sorted(values.items()):
        # 引号、反斜杠、换行的转义写法，Prometheus 和 JSON 一样
        where = ",".join(f"{k}={json.dumps(str(v), ensure_ascii=False)}" for k, v in zip(labels, key, strict=True))  # fmt: skip
        out += f"{name}{{{where}}} {value}\n"
    return out


def text(seen: Counter, locked: dict[tuple, int]) -> str:
    return lines("quant_events_recent", ("kind", "scope"), seen) + lines(
        "quant_circuit_latched", ("account", "strategy", "scope", "reason"), locked
    )


if __name__ == "__main__":
    folder, url, target = sys.argv[1:]
    try:
        with urllib.request.urlopen(url, timeout=5) as r:
            locked = latched(json.load(r))
    except OSError as e:  # 有「trader 没有应答」那条告警管着，事件照样要数
        print(f"问不到 trader 的状态，这一次没有熔断那一项：{e}", file=sys.stderr)
        locked = {}
    out = Path(target)
    tmp = out.with_suffix(".tmp")  # 换名字是原子的，不会被读到一半。node exporter 只认 .prom 结尾
    tmp.write_text(text(recent(Path(folder), time.time()), locked))
    tmp.replace(out)
