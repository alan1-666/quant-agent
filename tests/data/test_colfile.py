import json
from pathlib import Path

import numpy as np
import pytest

from research.data.colfile import read_dataset, write_dataset

# 这个目录里的文件是提交进仓库的。C++ 的测试（colfile_test.cpp）读的是同一份，
# 所以这里验证「Python 现在写出来的」和它逐字节相同，就等于验证了两边格式一致。
FIXTURE = Path(__file__).parents[2] / "libs/core/test/fixtures/py_dataset"


def fixture_columns() -> dict[str, np.ndarray]:
    return {
        "open_time_ns": np.array([0, 60_000_000_000, -1], dtype=np.int64),
        "close": np.array([6712310, -5, 2**62], dtype=np.int64),
        "volume": np.array([0.1, -2.5, 1e300], dtype=np.float64),
    }


def test_python_output_is_byte_identical_to_the_fixture_cpp_reads(tmp_path):
    write_dataset(tmp_path, fixture_columns())
    names = sorted(p.name for p in FIXTURE.iterdir())
    assert (
        names
        == sorted(p.name for p in tmp_path.iterdir())
        == ["close.bin", "meta.json", "open_time_ns.bin", "volume.bin"]
    )
    for name in names:
        assert (tmp_path / name).read_bytes() == (FIXTURE / name).read_bytes(), name


def test_round_trip_preserves_values_and_order(tmp_path):
    write_dataset(tmp_path, fixture_columns())
    back = read_dataset(tmp_path)
    assert list(back) == ["open_time_ns", "close", "volume"]
    for name, array in fixture_columns().items():
        assert back[name].dtype == array.dtype
        assert (back[name] == array).all()
    meta = json.loads((tmp_path / "meta.json").read_text())
    assert meta == {
        "format": 1,
        "rows": 3,
        "columns": [
            {"name": "open_time_ns", "type": "i64"},
            {"name": "close", "type": "i64"},
            {"name": "volume", "type": "f64"},
        ],
    }


@pytest.mark.parametrize(
    "columns",
    [
        {"a": np.zeros(2, dtype=np.int64), "b": np.zeros(3, dtype=np.int64)},  # 行数不一致
        {"Bad-Name": np.zeros(1, dtype=np.int64)},
        {"a": np.zeros(1, dtype=np.int32)},  # 不做隐式转换
        {"a": np.zeros(1, dtype=np.float32)},
        {"a": np.array(["x"])},
    ],
)
def test_rejects_bad_input(tmp_path, columns):
    with pytest.raises(ValueError):
        write_dataset(tmp_path, columns)


def test_truncated_column_is_detected(tmp_path):
    write_dataset(tmp_path, fixture_columns())
    (tmp_path / "close.bin").write_bytes(b"\0" * 16)
    with pytest.raises(ValueError, match="对不上"):
        read_dataset(tmp_path)


def test_dataset_is_incomplete_while_being_rewritten(tmp_path):
    write_dataset(tmp_path, fixture_columns())
    with pytest.raises(ValueError):
        write_dataset(tmp_path, {"a": np.zeros(1, dtype=np.int32)})
    assert not (tmp_path / "meta.json").exists()  # 重写失败后不留一个指向旧数据的 meta
