"""列文件：回测的输入输出格式。和 C++ 的 libs/core/colfile 是同一种格式，逐字节兼容。

一个数据集是一个目录：每列一个 `<列名>.bin`（8 字节小端的 int64 或 float64 原样排列），
加一个 `meta.json`。meta.json 最后写，所以目录里有它就说明各列都写完了。
"""

import json
import re
from pathlib import Path

import numpy as np

FORMAT = 1
_TYPES = {"i64": "<i8", "f64": "<f8"}
_NAME = re.compile(r"[a-z0-9_]+")


def write_dataset(path: Path, columns: dict[str, np.ndarray]) -> None:
    """columns 的顺序就是 meta.json 里的顺序。数组必须已经是 int64 或 float64，不做隐式转换。"""
    rows = {len(a) for a in columns.values()}
    if len(rows) != 1:
        raise ValueError(f"各列行数不一致：{ {k: len(v) for k, v in columns.items()} }")
    path.mkdir(parents=True, exist_ok=True)
    (path / "meta.json").unlink(missing_ok=True)  # 重写期间数据集是「没写完」的状态
    meta = []
    for name, array in columns.items():
        if not _NAME.fullmatch(name):
            raise ValueError(f"列名只能用小写字母、数字和下划线：{name!r}")
        kind = {"i": "i64", "f": "f64"}.get(array.dtype.kind)
        if kind is None or array.dtype.itemsize != 8:
            raise ValueError(f"列 {name} 的类型是 {array.dtype}，只支持 int64 和 float64")
        array.astype(_TYPES[kind], copy=False).tofile(path / f"{name}.bin")
        meta.append({"name": name, "type": kind})
    # 写法和 C++ 的 nlohmann::json::dump() 一致：没有空格，键的顺序固定
    text = json.dumps(
        {"format": FORMAT, "rows": rows.pop(), "columns": meta}, separators=(",", ":")
    )
    (path / "meta.json").write_text(text + "\n")


def read_dataset(path: Path) -> dict[str, np.ndarray]:
    meta = json.loads((path / "meta.json").read_text())
    if meta["format"] != FORMAT:
        raise ValueError(f"{path}：不认识的格式版本 {meta['format']}")
    out = {}
    for column in meta["columns"]:
        file = path / f"{column['name']}.bin"
        if file.stat().st_size != meta["rows"] * 8:
            raise ValueError(f"{file}：文件大小和行数对不上")
        out[column["name"]] = np.fromfile(file, dtype=_TYPES[column["type"]])
    return out
