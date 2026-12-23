"""把 trader 写的结果文件灌进库（表结构见 schema.sql）。

    python -m research.live.ship <目录>

目录里每个 *.jsonl 一行一个对象，格式见 docs/notes/approval.md。每次运行从上次停下的地方接着灌，灌完就退出，
由定时器反复拉起。先提交数据再记进度，中间断了就会重灌一段；主键挡住重复，所以不会重复计。

坏行：报错，进度停在那一行，后面的不灌，也不跳过。别的文件照灌，最后以非零退出。
"""

import json
import os
import sys
from pathlib import Path

import psycopg
from psycopg.types.json import Jsonb

from research.registry import store

BATCH = 1000
LINE_MAX = 1 << 20
MODES = ("paper", "live")
# 类型都对、库却不收：数字超范围、文字里有 NUL、单独的代理字符（编不成 UTF-8）。断线不算，那不是行的问题
REFUSED = (psycopg.DataError, psycopg.IntegrityError, UnicodeEncodeError)
# 列名 → 类型。和 schema.sql 一一对应，多一个少一个都算坏行。
TABLES = {
    "fill": ("live_fill", {
        "account_id": int, "seq": int, "boot": int, "mode": str, "strategy_id": int, "instrument_id": int, "ts_ns": int,
        "cl_id": int, "side": int, "is_maker": bool, "price": int, "qty": int, "fee": int}),
    "equity": ("live_equity", {
        "account_id": int, "ts_ns": int, "mode": str, "strategy_id": int, "equity": int, "fees": int, "funding": int}),
    "event": ("live_event", {"boot": int, "seq": int, "ts_ns": int, "kind": str, "scope": str, "detail": dict}),
}  # fmt: skip


class BadLine(Exception):
    def __init__(self, index: int, why: str):
        super().__init__(why)
        self.index = index


def parse(line: bytes) -> tuple[str, list]:
    try:
        row = json.loads(line)
    except (ValueError, RecursionError) as e:
        raise ValueError(f"不是合法的 JSON：{e}") from None
    if not isinstance(row, dict) or not isinstance(row.get("t"), str) or row["t"] not in TABLES:
        raise ValueError("不是对象，或者 t 不是 fill、equity、event")
    table, columns = TABLES[row.pop("t")]
    if row.keys() != columns.keys():
        raise ValueError(f"{table} 的字段不对：多了 {sorted(row.keys() - columns.keys())}，少了 {sorted(columns.keys() - row.keys())}")  # fmt: skip
    for name, kind in columns.items():
        if type(row[name]) is not kind:  # 不用 isinstance：True 也是 int，1.0 不能当成 1
            raise ValueError(f"{name} 应该是 {kind.__name__}，实际是 {row[name]!r:.100}")
    if (mode := row.get("mode", "live")) not in MODES:
        raise ValueError(f"mode 只能是 paper 或 live：{mode!r:.100}")
    return table, [Jsonb(row[n]) if k is dict else row[n] for n, k in columns.items()]


def insert(conn, rows: list[tuple[str, list]]) -> None:
    """一批写进去，要么全进要么全不进。交易机的账号只有插入权限，所以不写冲突列。"""
    with conn.transaction(), conn.cursor() as cur:
        for table, columns in TABLES.values():
            if mine := [values for t, values in rows if t == table]:
                cur.executemany(
                    f"insert into {table} ({', '.join(columns)}) values ({', '.join(['%s'] * len(columns))}) on conflict do nothing",
                    mine,
                )


def ship_lines(conn, lines: list[bytes]) -> None:
    """有坏行时，把它前面的写进去，再抛 BadLine。"""
    rows, bad = [], None
    for i, line in enumerate(lines):
        try:
            rows.append(parse(line))
        except ValueError as e:
            bad = BadLine(i, str(e))
            break
    try:
        insert(conn, rows)
    except REFUSED:  # 一行行来，找出是哪一行
        for i, row in enumerate(rows):
            try:
                insert(conn, [row])
            except REFUSED as e:
                raise BadLine(i, str(e).splitlines()[0]) from None
    if bad:
        raise bad


def ship_file(conn, path: Path, state: dict, save) -> None:
    with open(path, "rb") as f:
        info = os.fstat(f.fileno())
        old = state.setdefault(path.name, {"inode": info.st_ino, "offset": 0})
        offset = old["offset"]
        f.seek(max(offset - 1, 0))
        # 停下的地方前面一定是换行。不是的话，说明文件被截短以后又写长了
        if old["inode"] != info.st_ino or (offset and f.read(1) != b"\n"):
            print(f"{path.name}：文件被换过或截短了，从头再灌一遍", file=sys.stderr)
            offset = 0
            state[path.name] = {"inode": info.st_ino, "offset": 0}
            save()
        f.seek(offset)
        while True:
            lines = []
            while len(lines) < BATCH and (line := f.readline(LINE_MAX + 1)):
                if not line.endswith(b"\n"):
                    if len(line) > LINE_MAX:
                        lines.append(line)  # 太长，肯定解析不了，当坏行报出来
                    break  # 最后半行：trader 还没写完，下次再来
                lines.append(line)
            if not lines:
                return
            bad = None
            try:
                ship_lines(conn, lines)
            except BadLine as e:
                bad = e
            offset += sum(map(len, lines[: bad.index] if bad else lines))
            state[path.name] = {"inode": info.st_ino, "offset": offset}
            save()
            if bad:
                raise ValueError(f"{path.name} 第 {offset} 字节起的那一行灌不进去：{bad}")


def load_state(path: Path) -> dict:
    """每个文件灌到哪了。进度坏了就从头再灌：主键挡住重复，只是慢一点，不能因为它停住入库。"""
    if not path.exists():
        return {}
    try:
        state = json.loads(path.read_bytes())
        if all(type(s["inode"]) is int and type(s["offset"]) is int and s["offset"] >= 0 for s in state.values()):  # fmt: skip
            return state
        why = "字段不对"
    except (ValueError, RecursionError, AttributeError, KeyError, TypeError) as e:
        why = repr(e)
    print(f"{path.name} 坏了（{why}），所有文件从头再灌一遍", file=sys.stderr)
    return {}


def ship(conn, folder: Path) -> list[str]:
    """灌一遍，返回出错的文件和原因。"""
    state_file = folder / "ship.state.json"
    state = load_state(state_file)

    def save() -> None:
        tmp = state_file.with_suffix(".tmp")
        with open(tmp, "w") as f:
            f.write(json.dumps(state))
            f.flush()
            os.fsync(f.fileno())  # 先落盘再改名，否则断电后可能留下一个空文件
        tmp.replace(state_file)

    files, errors = sorted(folder.glob("*.jsonl")), []
    state = {f.name: state[f.name] for f in files if f.name in state}  # 清理掉的旧文件不再记
    for path in files:
        try:
            ship_file(conn, path, state, save)
            unfinished = path.stat().st_size - state[path.name]["offset"]
            if unfinished and path != files[-1]:
                errors.append(f"{path.name}：末尾有 {unfinished} 字节的半行，而且已经有更新的文件，多半是 trader 写到一半断了")  # fmt: skip
        except ValueError as e:
            errors.append(str(e))
    return errors


def main() -> None:
    folder = Path(sys.argv[1])
    if not folder.is_dir():
        sys.exit(f"{folder} 不是目录")
    with store.connect() as conn:
        if errors := ship(conn, folder):
            sys.exit("\n".join(errors))


if __name__ == "__main__":
    main()
