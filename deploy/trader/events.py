"""把 trader 最近的事件变成指标，好让 Grafana 告警。由 quant-events.timer 每分钟跑一次，只用标准库。

    python3 events.py /var/lib/quant/results /run/quant-events/quant.prom

trader 的 /metrics 里没有事件，它们只写进结果文件。这里数最近 10 分钟每种事件有几条，写成 node exporter
认的文本文件。不记进度：每次都从文件里重新数，重启、清理旧文件都不影响。不经过数据库，库断了告警照常。
"""

import json
import sys
import time
from collections import Counter
from pathlib import Path

WINDOW = 600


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


def text(seen: Counter) -> str:
    rows = [f"quant_events_recent{{kind={json.dumps(k)},scope={json.dumps(s)}}} {n}\n" for (k, s), n in sorted(seen.items())]  # fmt: skip
    return "# TYPE quant_events_recent gauge\n" + "".join(rows)


if __name__ == "__main__":
    out = Path(sys.argv[2])
    tmp = out.with_suffix(".tmp")  # 换名字是原子的，不会被读到一半。node exporter 只认 .prom 结尾
    tmp.write_text(text(recent(Path(sys.argv[1]), time.time())))
    tmp.replace(out)
