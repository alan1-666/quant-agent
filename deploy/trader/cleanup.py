"""删交易机上的旧文件，别把磁盘写满。由 quant-cleanup.timer 每小时跑一次，只用标准库。

    python3 cleanup.py /var/lib/quant

磁盘满了，trader 写不了核心日志就会退出，而且起不来。所以录制（最大的一块）让位给交易。

  record/   行情录制：留 14 天。剩余空间不到 20 GB，就从最旧的删起，最近两小时的不动
  state/    核心线程的日志、策略输入日志：留 30 天。最后一次启动的不动，不管多旧，正在写
  results/  成交、权益、事件：留 30 天。没有全部进库的不删，最新的一个不删

state.json、模拟账户、链上流水（journal/）不在这里面，一个字节都不碰。
删完空间还是不够就以非零退出，会有告警。ponytail: 删掉就没了，不转存；要留的录制先拷走（trade-host.md）。
"""

import json
import re
import shutil
import sys
import time
from pathlib import Path

DAY = 86_400
RECORD_DAYS, LOG_DAYS = 14, 30
# 要比 trader 自己停录制的下限（min_free_gb，默认 10）高，不然它先停了，这里还没开始删
MIN_FREE = 20 * 2**30


def expired(files: list[Path], days: int, now: float) -> list[Path]:
    return [f for f in files if f.stat().st_mtime < now - days * DAY]


def old_logs(state: Path, now: float) -> list[Path]:
    """核心日志一次启动有三个文件，名字里是启动时刻。"""
    boots: dict[int, list[Path]] = {}
    for f in state.glob("core-*"):
        if m := re.fullmatch(r"core-(\d+)\.(rec|out|accounts\.jsonl)", f.name):
            boots.setdefault(int(m[1]), []).append(f)
    boots.pop(max(boots, default=0), None)
    # 三个文件一起删：缺一个就重放不了，留着没用
    done = [group for group in boots.values() if len(expired(group, LOG_DAYS, now)) == len(group)]
    return sum(done, []) + expired([*state.glob("inputs/*.log")], LOG_DAYS, now)


def old_results(results: Path, now: float) -> list[Path]:
    files = sorted(results.glob("*.jsonl"))[:-1]
    progress = results / "ship.state.json"
    if not files or not progress.exists():
        return []
    shipped = json.loads(progress.read_text())
    out = []
    for f in expired(files, LOG_DAYS, now):
        info, seen = f.stat(), shipped.get(f.name, {"inode": 0, "offset": 0})
        if (seen["inode"], seen["offset"]) == (info.st_ino, info.st_size):
            out.append(f)
    return out


def cleanup(root: Path, now: float, free=lambda p: shutil.disk_usage(p).free) -> str | None:
    """返回没解决的问题，没有就是 None。"""
    record = sorted((root / "record").glob("*/*.rec"), key=lambda f: f.stat().st_mtime)
    gone = expired(record, RECORD_DAYS, now) + old_logs(root / "state", now) + old_results(root / "results", now)  # fmt: skip
    size = 0

    def remove(f: Path) -> None:
        nonlocal size
        size += f.stat().st_size
        f.unlink()

    for f in gone:
        remove(f)
    early = [f for f in record if f not in gone and f.stat().st_mtime < now - 7200]
    while early and free(root) < MIN_FREE:
        gone.append(early.pop(0))
        remove(gone[-1])
        print(f"空间不够，提前删了 {gone[-1].relative_to(root)}")
    print(f"删了 {len(gone)} 个文件，{size / 1e6:.0f} MB；剩 {free(root) / 2**30:.1f} GB")
    if free(root) < MIN_FREE:
        return f"能删的都删了，只剩 {free(root) / 2**30:.1f} GB，看看是什么占的：du -xh / | sort -h | tail -30"  # fmt: skip
    return None


if __name__ == "__main__":
    folder = Path(sys.argv[1])
    if not (folder / "record").is_dir():
        sys.exit(f"{folder} 里没有 record，不像是数据目录")
    sys.exit(cleanup(folder, time.time()))
