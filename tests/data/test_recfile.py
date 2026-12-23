import sys
from pathlib import Path

import polars as pl
import pytest

from research.data import recfile
from research.data.recfile import RawFrame, read, read_raw

# C++ 写出来的（libs/core/test/recfile_test.cpp 的 FixtureIsUpToDate），不是这里生成的。
FIXTURES = Path(__file__).parents[2] / "libs/core/test/fixtures/recfile"
MSGS, RAW = FIXTURES / "msgs.rec", FIXTURES / "raw.rec"

# 和 C++ 测试里的 kSamples 是同一组值，每个字段都不同，所以字段错位会对不上。
EXPECTED = {
    "Bbo": dict(exch_ts=101, recv_ts=102, instrument_id=103, reserved=104, bid=105, bid_qty=106,
                ask=107, ask_qty=108),
    "Kline": dict(exch_ts=201, recv_ts=202, open_time_ns=203, instrument_id=204, backfill=1,
                  open=205, high=206, low=207, close=208, volume=209, liquidity=0.5,
                  gas_price_wei=210),
    "Funding": dict(exch_ts=301, recv_ts=302, instrument_id=303, settled=1, mark=304, index=305,
                    rate=-306, next_ns=307),
    "MdStatus": dict(recv_ts=401, venue=2, instrument_id=402, state=2, reserved=403),
    "Exec": dict(recv_ts=501, account_id=502, reserved=503, ts_ns=504, cl_id=505,
                 instrument_id=506, status=3, reason=4, side=1, is_maker=True, fill_price=507,
                 fill_qty=508, fee=-509),
    "NotFound": dict(recv_ts=601, cl_id=602, account_id=603, instrument_id=604),
    "AccountState": dict(exch_ts=701, recv_ts=702, snapshot_id=703, account_id=704,
                         n_positions=705, wallet=706, equity=707, maint_margin=708),
    "PositionState": dict(recv_ts=801, snapshot_id=802, account_id=803, instrument_id=804,
                          position=-805, entry_price=806, liq_price=807),
    "TargetWeight": dict(bar_close_ns=901, strategy_id=902, instrument_id=903, index=904, n=905,
                         weight=-0.25),
    "StrategyStatus": dict(ts=1001, strategy_id=1002, state=1),
    "Tick": dict(now_ns=1101),
    "AdminCmd": dict(ts=1201, kind=5, scope=3, scope_id=1202, reserved=1203),
    "StrategyView": dict(ts=1301, strategy_id=1302, instrument_id=1303, position_weight=0.125),
}  # fmt: skip


def test_reads_what_cpp_wrote():
    data = read(MSGS)
    assert data.keys() == EXPECTED.keys()
    for name, fields in EXPECTED.items():
        assert len(data[name]) == (2 if name == "Tick" else 1)
        row = data[name][0]
        assert dict(zip(row.dtype.names, row.item(), strict=True)) == fields, name
    assert data["Tick"]["now_ns"].tolist() == [1101, 1102]
    assert read_raw(RAW) == [
        RawFrame(1, 7, b'{"a":1}'),
        RawFrame(2, 8, b""),
        RawFrame(3, 7, b"\x00\xff\n"),
    ]


def test_wrong_reader_or_damaged_file_is_an_error(tmp_path):
    with pytest.raises(ValueError, match="read_raw"):
        read(RAW)
    with pytest.raises(ValueError, match="要用 read"):
        read_raw(MSGS)
    good = MSGS.read_bytes()
    bad = tmp_path / "bad.rec"
    # 魔数、格式、消息版本、种类、第一条的长度、第一条的类型号
    for at in (0, 4, 8, 12, 88, 92):
        bad.write_bytes(good[:at] + b"\x4d" + good[at + 1 :])
        with pytest.raises(ValueError, match="bad.rec"):
            read(bad)
    bad.write_bytes(good[:50])
    with pytest.raises(ValueError, match="文件头"):
        read(bad)


@pytest.mark.parametrize("fixture, reader", [(MSGS, read), (RAW, read_raw)])
def test_stops_at_the_last_whole_record(tmp_path, fixture, reader):
    torn = tmp_path / "torn.rec"
    torn.write_bytes(fixture.read_bytes()[:-1])
    with pytest.warns(UserWarning, match="没写完"):
        got = reader(torn)
    if reader is read:
        assert got["Tick"]["now_ns"].tolist() == [1101]  # 最后写的那条 Tick 没了
        assert len(got["StrategyView"]) == 1
    else:
        assert [f.recv_ts for f in got] == [1, 2]


@pytest.mark.parametrize("fixture, reader", [(MSGS, read), (RAW, read_raw)])
def test_zeros_at_the_end_are_a_torn_tail(tmp_path, fixture, reader):
    """断电：长度变了、内容没落盘。规则和 C++ 测试 ZerosAtTheEndAreATornTail 一致。"""
    good, torn = fixture.read_bytes(), tmp_path / "torn.rec"
    # 第二种：原始帧的头写了前 8 字节，后面是 0。对消息文件来说它是坏了
    tails = [bytes(4096)] + ([b"\5\0\0\0\2\0\0\0" + bytes(60)] if reader is read_raw else [])
    for tail in tails:
        torn.write_bytes(good + tail)
        with pytest.warns(UserWarning, match="没写完"):
            got = reader(torn)
        if reader is read:
            assert got["Tick"]["now_ns"].tolist() == [1101, 1102]
        else:
            assert got == read_raw(RAW)
    torn.write_bytes(good + bytes(100) + b"x")
    with pytest.raises(ValueError, match="坏了"):
        reader(torn)


def _lake(lake: Path) -> dict[str, pl.DataFrame]:
    return {
        p.relative_to(lake).as_posix(): pl.read_parquet(p) for p in sorted(lake.rglob("*.parquet"))
    }


def _convert(monkeypatch, root: Path, lake: Path) -> None:
    monkeypatch.setattr(sys, "argv", ["recfile", "--in", str(root), "--lake", str(lake)])
    recfile.main()


def test_lake_conversion_is_idempotent(tmp_path, monkeypatch):
    root, lake = tmp_path / "rec", tmp_path / "lake"
    good = MSGS.read_bytes()
    # 两个目录里的同名文件、内容还一样：是两份不同的录制，都要留下
    for venue in ("a", "b"):
        (root / venue).mkdir(parents=True)
        (root / venue / "00.rec").write_bytes(good)
    (root / "raw.rec").write_bytes(RAW.read_bytes())
    # 其中一个第一次转的时候还没写完
    (root / "b" / "00.rec").write_bytes(good[:-1])
    with pytest.warns(UserWarning, match="没写完"):
        _convert(monkeypatch, root, lake)
    ticks = "core_input/Tick/1970-01-01.parquet"
    assert _lake(lake)[ticks]["now_ns"].to_list() == [1101, 1101, 1102]

    (root / "b" / "00.rec").write_bytes(good)
    _convert(monkeypatch, root, lake)
    first = _lake(lake)
    assert first.keys() == {f"core_input/{name}/1970-01-01.parquet" for name in EXPECTED}
    assert first[ticks]["now_ns"].to_list() == [1101, 1101, 1102, 1102]
    assert first[ticks]["file"].to_list() == ["a/00.rec", "b/00.rec"] * 2
    kline = first["core_input/Kline/1970-01-01.parquet"].row(0, named=True)
    assert kline == EXPECTED["Kline"] | {"file": "a/00.rec", "seq": 1}

    _convert(monkeypatch, root, lake)
    second = _lake(lake)
    assert second.keys() == first.keys()
    assert all(second[k].equals(first[k]) for k in first)


def test_splits_by_utc_day(tmp_path):
    day = 86_400_000_000_000
    data = MSGS.read_bytes()
    # 最后一条 Tick 的内容就是文件的最后 8 字节，改成第二天的第一纳秒
    data = data[:-8] + day.to_bytes(8, "little")
    (tmp_path / "x.rec").write_bytes(data)
    assert recfile.store(tmp_path, tmp_path / "x.rec", tmp_path / "lake") == len(EXPECTED) + 1
    folder = tmp_path / "lake/core_input/Tick"
    assert pl.read_parquet(folder / "1970-01-01.parquet")["now_ns"].to_list() == [1101]
    assert pl.read_parquet(folder / "1970-01-02.parquet")["now_ns"].to_list() == [day]


def test_empty_folder_is_an_error(tmp_path, monkeypatch):
    with pytest.raises(SystemExit, match="没有匹配"):
        _convert(monkeypatch, tmp_path, tmp_path / "lake")
