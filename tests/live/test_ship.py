"""trader 的结果文件 → 库。"""

import json
import os
from pathlib import Path

import pytest

from research.live.ship import BATCH, LINE_MAX, ship

FILL = {"t": "fill", "account_id": 7, "seq": 1, "boot": 10, "mode": "live", "strategy_id": 1, "instrument_id": 2, "ts_ns": 5,
        "cl_id": 2**64 - 1, "side": -1, "is_maker": True, "price": 100, "qty": 3, "fee": -4}  # fmt: skip
EQUITY = {"t": "equity", "account_id": 7, "ts_ns": 60, "mode": "paper", "strategy_id": 1, "equity": 10**12, "fees": 1, "funding": -2}  # fmt: skip
EVENT = {"t": "event", "boot": 10, "seq": 1, "ts_ns": 5, "kind": "restart", "scope": "all", "detail": {"why": "升级", "n": [1]}}  # fmt: skip


def lines(*rows):
    return "".join(json.dumps(r, ensure_ascii=False) + "\n" for r in rows)


def count(conn):
    return [conn.execute(f"select count(*) as n from live_{t}").fetchone()["n"] for t in ("fill", "equity", "event")]  # fmt: skip


def test_every_field_arrives_exactly(conn, tmp_path):
    (tmp_path / "10-000001.jsonl").write_text(lines(FILL, EQUITY, EVENT))
    assert ship(conn, tmp_path) == []
    for table, row in (("fill", FILL), ("equity", EQUITY), ("event", EVENT)):
        got = conn.execute(f"select * from live_{table}").fetchone()
        assert got == {k: v for k, v in row.items() if k != "t"}


def test_resumes_and_never_counts_twice(conn, tmp_path):
    f = tmp_path / "10-000001.jsonl"
    f.write_text(lines(*(FILL | {"seq": i} for i in range(BATCH * 2 + 5))))
    assert ship(conn, tmp_path) == [] and count(conn)[0] == BATCH * 2 + 5
    with open(f, "a") as out:
        out.write(lines(FILL | {"seq": 99_999}))
        out.write('{"t": "fi')  # trader 正写到一半
    assert ship(conn, tmp_path) == [] and count(conn)[0] == BATCH * 2 + 6
    with open(f, "a") as out:
        out.write(lines(FILL | {"seq": 100_000})[len('{"t": "fi') :])
    assert ship(conn, tmp_path) == [] and count(conn)[0] == BATCH * 2 + 7
    (tmp_path / "ship.state.json").unlink()  # 进度丢了，从头重灌
    assert ship(conn, tmp_path) == [] and count(conn)[0] == BATCH * 2 + 7


def test_a_crash_between_commit_and_progress_does_not_duplicate(conn, tmp_path, monkeypatch):
    (tmp_path / "10-000001.jsonl").write_text(lines(FILL, EQUITY, EVENT))
    from research.live import ship as module

    with monkeypatch.context() as m:
        m.setattr(module.json, "dumps", lambda *a: (_ for _ in ()).throw(RuntimeError("断电")))
        with pytest.raises(RuntimeError):
            ship(conn, tmp_path)
    assert count(conn) == [1, 1, 1] and not (tmp_path / "ship.state.json").exists()
    assert ship(conn, tmp_path) == [] and count(conn) == [1, 1, 1]


@pytest.mark.parametrize(
    "bad, why",
    [
        ("not json", "不是合法的 JSON"),
        ("", "不是合法的 JSON"),
        ("[1]", "不是对象"),
        (json.dumps(FILL | {"t": "candidate"}), "t 不是"),
        (json.dumps(FILL | {"extra": 1}), "多了 ['extra']"),
        (json.dumps({k: v for k, v in FILL.items() if k != "fee"}), "少了 ['fee']"),
        (json.dumps(FILL | {"price": 100.0}), "price 应该是 int"),
        (json.dumps(FILL | {"price": "100"}), "price 应该是 int"),
        (json.dumps(FILL | {"qty": True}), "qty 应该是 int"),
        (json.dumps(FILL | {"is_maker": 1}), "is_maker 应该是 bool"),
        (json.dumps(FILL | {"mode": "test"}), "mode 只能是"),
        (json.dumps(FILL | {"side": 0}), "side"),  # 下面四个是库拒绝的
        (json.dumps(FILL | {"price": 2**63}), "out of range"),
        (json.dumps(FILL | {"cl_id": 10**20}), "overflow"),
        (json.dumps(EVENT | {"kind": "a\x00"}), "NUL"),
        (json.dumps(EVENT | {"kind": "\ud800"}), "surrogates not allowed"),  # 单独的代理字符
        (json.dumps(EVENT | {"detail": {"why": "\ud800"}}), "invalid input syntax"),
        ("[" * 100_000, "不是合法的 JSON"),
        ("x" * (LINE_MAX + 10), "不是合法的 JSON"),
    ],
)
def test_stops_at_a_bad_line_and_ships_everything_before_it(conn, tmp_path, bad, why):
    f = tmp_path / "10-000001.jsonl"
    good = lines(FILL, FILL | {"seq": 2})
    f.write_text(good + bad + "\n" + lines(FILL | {"seq": 3}))
    (tmp_path / "20-000001.jsonl").write_text(lines(EVENT))
    for _ in range(2):  # 不修就一直停在那里，不会跳过去
        errors = ship(conn, tmp_path)
        assert len(errors) == 1 and why in errors[0], errors
        assert f"10-000001.jsonl 第 {len(good)} 字节" in errors[0] and len(errors[0]) < 600
        assert count(conn) == [2, 0, 1]  # 别的文件不受影响
    f.write_text(good + lines(FILL | {"seq": 3}))
    assert ship(conn, tmp_path) == [] and count(conn) == [3, 0, 1]


def test_rotation_and_truncation(conn, tmp_path, capsys):
    a, b = tmp_path / "10-000001.jsonl", tmp_path / "10-000002.jsonl"
    a.write_text(lines(FILL, FILL | {"seq": 2}))
    b.write_text(lines(FILL | {"seq": 3}))
    assert ship(conn, tmp_path) == [] and count(conn)[0] == 3
    a.unlink()  # 旧文件清理掉
    b.write_text("")  # 截短
    assert ship(conn, tmp_path) == [] and "截短" in capsys.readouterr().err
    b.write_text(lines(FILL | {"seq": 4}))
    assert ship(conn, tmp_path) == [] and count(conn)[0] == 4
    new = tmp_path / "x"  # 同一个名字换成了另一个文件，而且更长
    new.write_text(lines(FILL | {"seq": 5}, FILL | {"seq": 6}, FILL | {"seq": 7}))
    new.replace(b)
    assert ship(conn, tmp_path) == [] and count(conn)[0] == 7


def test_a_torn_tail_in_an_old_file_is_reported(conn, tmp_path):
    (tmp_path / "10-000001.jsonl").write_text(lines(FILL) + '{"t": "fi')
    assert ship(conn, tmp_path) == []  # 还是最新的文件：等它写完
    (tmp_path / "20-000001.jsonl").write_text(lines(EVENT))
    errors = ship(conn, tmp_path)
    assert count(conn) == [1, 0, 1] and "10-000001.jsonl：末尾有 9 字节的半行" in errors[0]


@pytest.mark.parametrize(
    "state", ["", "{", "[]", "\xff", '{"10-000001.jsonl": {}}', '{"10-000001.jsonl": {"inode": 1, "offset": -9}}']
)  # fmt: skip
def test_a_corrupt_progress_file_does_not_stop_shipping(conn, tmp_path, capsys, state):
    (tmp_path / "10-000001.jsonl").write_text(lines(FILL, EVENT))
    assert ship(conn, tmp_path) == []
    (tmp_path / "ship.state.json").write_text(state, encoding="latin-1")
    assert ship(conn, tmp_path) == [] and count(conn) == [1, 0, 1]
    assert "ship.state.json 坏了" in capsys.readouterr().err  # 不是悄悄重来
    assert ship(conn, tmp_path) == [] and capsys.readouterr().err == ""


def test_progress_is_on_disk_before_it_gets_its_name(conn, tmp_path, monkeypatch):
    """断电没法真试，只核对顺序：先落盘，再改名。"""
    from research.live import ship as module

    done, sync, replace = [], os.fsync, Path.replace
    monkeypatch.setattr(
        module.os, "fsync", lambda fd: (sync(fd), done.append(os.fstat(fd).st_size))
    )
    monkeypatch.setattr(Path, "replace", lambda a, b: (done.append("改名"), replace(a, b))[1])
    (tmp_path / "10-000001.jsonl").write_text(lines(FILL))
    assert ship(conn, tmp_path) == []
    assert done == [(tmp_path / "ship.state.json").stat().st_size, "改名"]
