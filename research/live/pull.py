"""交易机上的小程序：从登记库取策略，写到本地目录。trader 自己不连数据库，只读这个目录。

    python -m research.live.pull <目录>

目录里有 strategies.d/（每个策略一个子目录）和 demotions/（降级记录），格式见 docs/notes/approval.md。
每分钟由定时器拉起一次。登记库连不上就报错退出，本地什么都不动，trader 照常跑已经加载的策略。
这里不做安全判断：签名、哈希、过期都由 trader 自己验。
"""

import ctypes
import hashlib
import json
import os
import shutil
import sys
import time
from pathlib import Path

from research.registry import store


def record_demotion(root: Path, strategy_id: int, ts_ns: int) -> None:
    """记一次降级。文件名就是记录，内容是空的：建文件本身是原子的，trader 和这里同时记也不会互相盖掉。"""
    folder = root / "demotions"
    fd = os.open(folder / f"{strategy_id}.{ts_ns}", os.O_WRONLY | os.O_CREAT, 0o644)
    os.fsync(fd)
    os.close(fd)
    _fsync(folder)


def last_demotion(root: Path, strategy_id: int) -> int:
    """最近一次降级的时间，没有就是 0。"""
    return max((int(f.name.split(".")[1]) for f in (root / "demotions").glob(f"{strategy_id}.*")), default=0)  # fmt: skip


def _fsync(folder: Path) -> None:
    fd = os.open(folder, os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def _exchange(a: Path, b: Path) -> None:
    """一步交换两个目录的名字，中间没有「目录不存在」的瞬间。rename 盖不了非空目录，标准库也没有这个。"""
    libc = ctypes.CDLL(None, use_errno=True)
    x, y = os.fsencode(a), os.fsencode(b)
    if sys.platform == "darwin":
        rc = libc.renamex_np(x, y, 2)  # RENAME_SWAP
    else:
        rc = libc.renameat2(-100, x, -100, y, 2)  # AT_FDCWD、RENAME_EXCHANGE
    if rc != 0:
        code = ctypes.get_errno()
        raise OSError(code, f"交换目录失败：{os.strerror(code)}", str(b))


def write_strategy(folder: Path, files: dict[str, bytes]) -> None:
    """把一个策略目录整个换成新的。先写全、落盘，再换名字；trader 看到的不是旧的一套就是新的一套。

    换下来的那套留在 .tmp- 目录里，下次写之前才删：trader 可能正拿着它的句柄在读。
    """
    tmp = folder.with_name(f".tmp-{folder.name}")
    shutil.rmtree(tmp, ignore_errors=True)  # 上次换下来的，或者断在中间留下的
    tmp.mkdir()
    for name, data in files.items():
        with open(tmp / name, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
    _fsync(tmp)
    if folder.exists():
        _exchange(tmp, folder)
    else:
        tmp.rename(folder)
    _fsync(folder.parent)


def remove_strategy(folder: Path) -> None:
    if folder.exists():
        tmp = folder.with_name(f".tmp-{folder.name}")
        shutil.rmtree(tmp, ignore_errors=True)
        folder.rename(tmp)
        _fsync(folder.parent)


def wanted(d: dict) -> tuple[bytes, bytes | None]:
    """一个部署对应的 manifest.json 和 approval.json。"""
    live = d["stage"] in store.LIVE_STAGES
    if live and d["payload"] is None:
        raise ValueError(f"阶段是 {d['stage']}，登记库里却没有对应的批准")
    signed = json.loads(d["payload"]) if live else None
    manifest = {
        "candidate_id": d["candidate_id"], "strategy_id": d["strategy_id"], "sha256": d["wasm_sha256"], "stage": d["stage"],
        "account_id": signed["account_id"] if live else d["paper_account_id"], "mode": "live" if live else "paper",
        "capital": signed["max_capital"] if live else d["capital"],
        "leverage_bp": signed["max_leverage_bp"] if live else d["leverage_bp"], "instruments": d["instruments"],
    }  # fmt: skip
    approval = {k: d[k] for k in ("payload", "signature", "key_id")}
    return (json.dumps(manifest, indent=1) + "\n").encode(), (json.dumps(approval, indent=1) + "\n").encode() if live else None  # fmt: skip


def _local(folder: Path) -> dict[str, bytes]:
    names = ("manifest.json", "approval.json", "strategy.wasm")
    return {n: (folder / n).read_bytes() for n in names if (folder / n).exists()}


def _was_live(files: dict[str, bytes]) -> bool:
    """本地原来是不是实盘。清单读不懂时当作是：多记一次降级只是要重新批准，漏记会放过旧签名。"""
    if not files:
        return False
    try:
        return json.loads(files["manifest.json"])["stage"] != "PAPER"
    except (ValueError, KeyError, TypeError):
        return True


def pull_one(conn, root: Path, d: dict, now_ns: int) -> str | None:
    """同步一个策略，返回做了什么；没有变化返回 None。"""
    sid, stage = d["strategy_id"], d["stage"]
    # 策略号要拿来拼路径，而登记库可能在别人手里：写成 ../demotions 的话，会把本机的降级记录挪走，旧签名就复活了
    if type(sid) is not int or not 0 < sid < 2**31:
        raise ValueError("策略号不是正整数，没有动任何文件")
    folder = root / "strategies.d" / str(sid)
    old = _local(folder)
    stays_live = stage in store.LIVE_STAGES
    # 降级时间以本机看到的为准。先记下再改清单：断在中间的话，旧签名已经作废，不会留下空子
    if _was_live(old) and not stays_live:
        record_demotion(root, sid, now_ns)
    # 停机期间可能降级后又重新批准过，本机一次都没看到。按登记库的历史补记，只会更严
    elif d["demoted_at"]:
        at = min(int(d["demoted_at"].timestamp()) * 10**9 + d["demoted_at"].microsecond * 1000, now_ns)  # fmt: skip
        if at > last_demotion(root, sid):
            record_demotion(root, sid, at)

    if stage == "RETIRED":
        remove_strategy(folder)
        return "已下线，删掉本地目录" if old else None
    manifest, approval = wanted(d)
    new = {"manifest.json": manifest, **({"approval.json": approval} if approval else {})}
    wasm = old.get("strategy.wasm")
    if wasm is None or hashlib.sha256(wasm).hexdigest() != d["wasm_sha256"]:
        wasm = store.wasm(conn, d["candidate_id"])
        if (got := hashlib.sha256(wasm).hexdigest()) != d["wasm_sha256"]:
            raise ValueError(f"登记库里的模块和它的哈希对不上：{got}")
    new["strategy.wasm"] = wasm
    if new == old:
        return None
    write_strategy(folder, new)
    return f"写好了，{stage}"


def pull(conn, root: Path, now_ns: int) -> tuple[list[str], list[str]]:
    """同步所有策略。返回（做了的事，出错的）。一个出错不影响别的；登记库里没有的本地策略只报错，不删。"""
    # 先建 demotions，所以有 strategies.d 就一定有过它。丢了不能补个空的：那等于说「没降过级」，旧签名会复活
    if (root / "strategies.d").exists() and not (root / "demotions").is_dir():
        return [], [f"{root / 'demotions'} 不见了，降级记录丢了。由人重建，并给每个实盘过的策略补一条现在的记录（办法见 docs/notes/approval.md）"]  # fmt: skip
    for sub in ("demotions", "strategies.d"):
        (root / sub).mkdir(parents=True, exist_ok=True)
    lines, errors, known = [], [], set()
    for d in store.deployments(conn):
        known.add(str(d["strategy_id"]))
        if d["stage"] not in ("PAPER", *store.LIVE_STAGES, "RETIRED"):
            continue
        try:
            if did := pull_one(conn, root, d, now_ns):
                lines.append(f"策略 {d['strategy_id']}：{did}")
        except Exception as e:  # 库里的内容什么样都可能，一行坏的不能挡住别的策略降级
            errors.append(f"策略 {d['strategy_id']!r:.100}：{type(e).__name__}：{e}")
    for f in sorted((root / "strategies.d").iterdir()):
        if f.name not in known and not f.name.startswith(".tmp-"):
            errors.append(f"{f.name}：本地有、登记库里没有，没有动它")
    return lines, errors


def main() -> None:
    with store.connect() as conn:
        lines, errors = pull(conn, Path(sys.argv[1]), time.time_ns())
    print("\n".join(lines))
    if errors:
        sys.exit("\n".join(errors))


if __name__ == "__main__":
    main()
