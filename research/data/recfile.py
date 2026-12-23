"""记录文件：trader 写的归一化行情、core 输入日志、原始帧。格式见 libs/core/include/quant/core/recfile.hpp。

结构体的布局和 libs/core/include/quant/core/msg.hpp 逐字节一致，那边改了这里要一起改。
两边用同一份夹具互相核对（libs/core/test/fixtures/recfile）。

    python -m research.data.recfile --in data/rec --lake data/lake/live

把 --in 目录下的全部 .rec 文件转成 Parquet：

    <lake>/<market|core_input>/<类型>/<UTC 日期>.parquet

每一行带着来源：file 是相对 --in 的路径，seq 是它在文件里的序号。重复转同一个文件时先删掉它上次
留下的行再写，所以转几次结果都一样；没写完的文件先转一次、写完后再转一次也没问题。
因此 --in 每次都要给同一个根目录。原始帧文件不进数据湖，跳过。
"""

import argparse
import struct
import warnings
from datetime import UTC, datetime
from pathlib import Path
from typing import NamedTuple

import numpy as np
import polars as pl

FORMAT = 1
MSG_VERSION = 1  # 对应 msg.hpp 的 kMsgVersion
HEADER = struct.Struct("<4sIIIQ64s")
KINDS = {1: "market", 2: "core_input", 3: "raw"}
MAX_RAW_FRAME = 16 << 20

_I, _U, _F = "<i8", "<u4", "<f8"

# 类型号: (名字, 字段)。Exec 里嵌着的 ExecReport 摊平成一层。
_TYPES: dict[int, tuple[str, np.dtype]] = {
    number: (name, np.dtype(fields))
    for number, name, fields in [
        (1, "Bbo", [("exch_ts", _I), ("recv_ts", _I), ("instrument_id", _U), ("reserved", _U),
                    ("bid", _I), ("bid_qty", _I), ("ask", _I), ("ask_qty", _I)]),
        (2, "Kline", [("exch_ts", _I), ("recv_ts", _I), ("open_time_ns", _I),
                      ("instrument_id", _U), ("backfill", _U),
                      ("open", _I), ("high", _I), ("low", _I), ("close", _I), ("volume", _I),
                      ("liquidity", _F), ("gas_price_wei", _I)]),
        (3, "Funding", [("exch_ts", _I), ("recv_ts", _I), ("instrument_id", _U), ("settled", _U),
                        ("mark", _I), ("index", _I), ("rate", _I), ("next_ns", _I)]),
        (4, "MdStatus", [("recv_ts", _I), ("venue", _U), ("instrument_id", _U), ("state", _U),
                         ("reserved", _U)]),
        (5, "Exec", [("recv_ts", _I), ("account_id", _U), ("reserved", _U),
                     ("ts_ns", _I), ("cl_id", "<u8"), ("instrument_id", _U), ("status", "u1"),
                     ("reason", "u1"), ("side", "u1"), ("is_maker", "?"),
                     ("fill_price", _I), ("fill_qty", _I), ("fee", _I)]),
        (6, "NotFound", [("recv_ts", _I), ("cl_id", "<u8"), ("account_id", _U),
                         ("instrument_id", _U)]),
        (7, "AccountState", [("exch_ts", _I), ("recv_ts", _I), ("snapshot_id", _I),
                             ("account_id", _U), ("n_positions", _U),
                             ("wallet", _I), ("equity", _I), ("maint_margin", _I)]),
        (8, "PositionState", [("recv_ts", _I), ("snapshot_id", _I), ("account_id", _U),
                              ("instrument_id", _U), ("position", _I), ("entry_price", _I),
                              ("liq_price", _I)]),
        (9, "TargetWeight", [("bar_close_ns", _I), ("strategy_id", _U), ("instrument_id", _U),
                             ("index", _U), ("n", _U), ("weight", _F)]),
        (10, "StrategyStatus", [("ts", _I), ("strategy_id", _U), ("state", _U)]),
        (11, "Tick", [("now_ns", _I)]),
        (12, "AdminCmd", [("ts", _I), ("kind", _U), ("scope", _U), ("scope_id", _U),
                          ("reserved", _U)]),
        (13, "StrategyView", [("ts", _I), ("strategy_id", _U), ("instrument_id", _U),
                              ("position_weight", _F)]),
    ]
}  # fmt: skip

# 按哪个时间分日期。没列出的用 recv_ts。K 线用开盘时间，和数据湖里下载来的 K 线一致。
_DAY_KEY = {
    "Kline": "open_time_ns",
    "TargetWeight": "bar_close_ns",
    "StrategyStatus": "ts",
    "Tick": "now_ns",
    "AdminCmd": "ts",
    "StrategyView": "ts",
}


class RawFrame(NamedTuple):
    recv_ts: int
    conn: int
    frame: bytes


def _open(path: Path) -> tuple[str, bytes]:
    """核对文件头，返回种类和全部内容。"""
    data = Path(path).read_bytes()
    if len(data) < HEADER.size:
        raise ValueError(f"{path}：连文件头都不完整")
    magic, fmt, msg_version, kind, _, _ = HEADER.unpack_from(data)
    if magic != b"QREC":
        raise ValueError(f"{path}：不是记录文件")
    if fmt != FORMAT or kind not in KINDS:
        raise ValueError(f"{path}：不认识的格式版本 {fmt} 或种类 {kind}")
    if KINDS[kind] != "raw" and msg_version != MSG_VERSION:
        raise ValueError(f"{path}：消息版本是 {msg_version}，这里只认识 {MSG_VERSION}")
    return KINDS[kind], data


def _warn_torn(path: Path, extra: int) -> None:
    """文件还在写，或者进程被杀、断电，末尾就可能不完整。这是正常情况，但要让人看见。"""
    if extra:
        warnings.warn(f"{path}：末尾 {extra} 字节没写完，没有读", stacklevel=3)


def _zero_from(data: bytes, at: int) -> bool:
    """从 at 到末尾全是 0：断电时文件长度变了、内容没落盘。和 C++ 那边一样当作没写完。"""
    return data.count(0, at) == len(data) - at


def _scan(path: Path) -> tuple[str, dict[str, tuple[np.ndarray, np.ndarray]]]:
    """返回种类，和 {类型名: (结构化数组, 每条在文件里的序号)}。全部类型都有，没出现的是空数组。"""
    kind, data = _open(path)
    if kind == "raw":
        raise ValueError(f"{path}：这是原始帧文件，要用 read_raw")
    parts: dict[int, list[bytes]] = {number: [] for number in _TYPES}
    seqs: dict[int, list[int]] = {number: [] for number in _TYPES}
    at, seq = HEADER.size, 0
    head = struct.Struct("<IHH")
    sizes = {number: dtype.itemsize for number, (_, dtype) in _TYPES.items()}
    while at + head.size <= len(data):
        length, number, _ = head.unpack_from(data, at)
        if length == 0 and _zero_from(data, at):
            break
        if sizes.get(number) != length:
            raise ValueError(f"{path}：第 {at} 字节处坏了：类型号 {number}，长度 {length}")
        end = at + head.size + length
        if end > len(data):
            break
        parts[number].append(data[at + head.size : end])
        seqs[number].append(seq)
        at, seq = end, seq + 1
    _warn_torn(path, len(data) - at)
    return kind, {
        name: (np.frombuffer(b"".join(parts[n]), dtype=dtype), np.array(seqs[n], dtype=np.int64))
        for n, (name, dtype) in _TYPES.items()
    }


def read(path: Path) -> dict[str, np.ndarray]:
    """读一个行情文件或 core 输入日志。键是类型名，没出现的类型是空数组。各类型之间的先后顺序不保留。"""
    return {name: rows for name, (rows, _) in _scan(path)[1].items()}


def read_raw(path: Path) -> list[RawFrame]:
    kind, data = _open(path)
    if kind != "raw":
        raise ValueError(f"{path}：这是 {kind} 文件，要用 read")
    out = []
    at = HEADER.size
    head = struct.Struct("<IIq")
    while at + head.size <= len(data):
        length, conn, recv_ts = head.unpack_from(data, at)
        if length > MAX_RAW_FRAME:
            raise ValueError(f"{path}：第 {at} 字节处坏了：长度 {length}")
        if recv_ts <= 0:
            if _zero_from(data, at + 8):  # 0 可能从这个头的中间开始，只看收到时间往后的
                break
            raise ValueError(f"{path}：第 {at} 字节处坏了：收到时间 {recv_ts}")
        end = at + head.size + length
        if end > len(data):
            break
        out.append(RawFrame(recv_ts, conn, data[at + head.size : end]))
        at = end
    _warn_torn(path, len(data) - at)
    return out


# ---- 进数据湖 ----


def store(root: Path, path: Path, lake: Path) -> int:
    """把一个文件并进数据湖，返回写入的行数。原始帧文件返回 0。"""
    if _open(path)[0] == "raw":
        return 0
    kind, tables = _scan(path)
    source = path.relative_to(root).as_posix()
    written = 0
    for name, (rows, seq) in tables.items():
        if len(rows) == 0:
            continue
        key = _DAY_KEY.get(name, "recv_ts")
        df = pl.DataFrame({field: rows[field] for field in rows.dtype.names}).with_columns(
            file=pl.lit(source), seq=pl.Series(seq)
        )
        days = df[key] // 86_400_000_000_000
        for day in days.unique().sort():
            date = datetime.fromtimestamp(day * 86_400, UTC).strftime("%Y-%m-%d")
            out = lake / kind / name / f"{date}.parquet"
            part = df.filter(days == day)
            # ponytail: 每个文件都把当天的 Parquet 重写一遍；一天 24 个文件够用，再密就先攒一天再写
            if out.exists():
                part = pl.concat([pl.read_parquet(out).filter(pl.col("file") != source), part])
            out.parent.mkdir(parents=True, exist_ok=True)
            tmp = out.with_suffix(".part")
            part.sort(key, "file", "seq").write_parquet(tmp)
            tmp.rename(out)  # 写完再改名：中途断掉不会留下半个文件
        written += len(df)
    return written


def main() -> None:
    parser = argparse.ArgumentParser(description="记录文件转 Parquet")
    parser.add_argument("--in", dest="root", type=Path, required=True, help="记录文件的根目录")
    parser.add_argument("--lake", type=Path, default=Path("data/lake/live"))
    parser.add_argument("--glob", default="**/*.rec", help="只转一部分文件")
    args = parser.parse_args()
    files = sorted(args.root.glob(args.glob))
    if not files:
        raise SystemExit(f"{args.root} 下没有匹配 {args.glob} 的文件")
    for path in files:
        print(f"{path}：{store(args.root, path, args.lake)} 行")


if __name__ == "__main__":
    main()
