"""删交易机上的旧文件，别把磁盘写满。由 quant-cleanup.timer 每小时跑一次，只用标准库。

    python3 cleanup.py /var/lib/quant

磁盘满了，trader 写不了核心日志就会退出，而且起不来。最大的两块一样大：录制，和核心线程的日志，
每一条盘口两边各记一份。所以空间不够时，两块一起从最旧的删起。

  record/   行情录制：留 14 天。空间不够时提前删，最近两小时的不动，可能正在写
  state/    核心线程的日志、策略输入日志：留 30 天。空间不够时，以前各次启动的提前删。
            最后一次启动的不动，不管多旧、多大：正在写。它不滚动，重启 trader 以后才轮得到它（quant-restart.timer 每周重启一次）
  results/  成交、权益、事件：留 30 天。没有全部进库的不删，最新的一个不删

state.json、模拟账户、链上流水（journal/）不在这里面，一个字节都不碰。
删完空间还是不够就以非零退出，会有告警。ponytail: 删掉就没了，不转存；要留的先拷走（trade-host.md）。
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


def boots(state: Path) -> list[list[Path]]:
    """一次启动一组，按先后排：核心日志的三个文件，和每个策略的输入日志。总是一起删：核心日志缺一个就重放不了；
    输入日志每次启动都把几百天的预热重新记一遍，只删核心日志的话，盘会被它慢慢占满。"""
    out: dict[int, list[Path]] = {}
    for f in [*state.glob("core-*"), *state.glob("inputs/*.log")]:
        if m := re.fullmatch(r"(?:core-(\d+)\.(?:rec|out|accounts\.jsonl)|.+-(\d+)\.log)", f.name):
            out.setdefault(int(m[1] or m[2]), []).append(f)
    return [out[boot] for boot in sorted(out)]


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


def newest(group: list[Path]) -> float:
    return max(f.stat().st_mtime for f in group)


def cleanup(root: Path, now: float, free=lambda p: shutil.disk_usage(p).free) -> str | None:
    """返回没解决的问题，没有就是 None。"""
    state = root / "state"
    *ended, current = boots(state) or [[]]
    record = [[f] for f in (root / "record").glob("*/*.rec")]
    gone = [[f] for f in old_results(root / "results", now)]
    gone += [g for g in record if newest(g) < now - RECORD_DAYS * DAY]
    gone += [g for g in ended if newest(g) < now - LOG_DAYS * DAY]
    early = [g for g in record if g not in gone and newest(g) < now - 7200]
    early = sorted(early + [g for g in ended if g not in gone], key=newest)
    size = 0

    def remove(group: list[Path]) -> None:
        nonlocal size
        for f in group:
            size += f.stat().st_size
            f.unlink()

    for g in gone:
        remove(g)
    while early and free(root) < MIN_FREE:
        g = early.pop(0)
        gone.append(g)
        print(f"空间不够，提前删了 {'、'.join(str(f.relative_to(root)) for f in g)}")
        remove(g)
    print(f"删了 {sum(map(len, gone))} 个文件，{size / 1e6:.0f} MB；剩 {free(root) / 2**30:.1f} GB")
    if free(root) < MIN_FREE:
        busy = sum(f.stat().st_size for f in current) / 2**30
        return (
            f"能删的都删了，只剩 {free(root) / 2**30:.1f} GB。最后一次启动的日志占 {busy:.1f} GB，正在写，不能删："
            "要腾出它，挑个合适的时候重启 quant-trader，下一次清理就会删。别的看 du -xh / | sort -h | tail -30"
        )  # fmt: skip
    return None


if __name__ == "__main__":
    folder = Path(sys.argv[1])
    if not (folder / "record").is_dir():
        sys.exit(f"{folder} 里没有 record，不像是数据目录")
    sys.exit(cleanup(folder, time.time()))
