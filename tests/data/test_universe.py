import json
from pathlib import Path

from research.data.universe import months, select, shift


def test_shift_crosses_years():
    assert [shift("2020-01", k) for k in (-1, 0, 11, 12)] == ["2019-12", "2020-01", "2020-12", "2021-01"]  # fmt: skip


def test_selection_uses_only_the_past_and_keeps_members_until_they_fall_far_enough():
    every = months("2020-01", "2021-09")
    v = {s: dict.fromkeys(every, x) for s, x in {"A": 100.0, "B": 50.0, "C": 40.0, "D": 10.0}.items()}  # fmt: skip
    # C 从 2020-08 起放量：2020-04 那次不知道，2020-10 那次才进
    v["C"] |= dict.fromkeys(months("2020-08", "2021-09"), 90.0)
    v["B"] = {m: x for m, x in v["B"].items() if m <= "2021-01"}  # B 在 2021-01 下市
    # D 在 2020-10 之后才爆发，之前的月份不能受影响
    v["D"] |= dict.fromkeys(months("2020-10", "2021-09"), 1e6)
    v["NEW"] = dict.fromkeys(months("2020-08", "2021-09"), 1e9)  # 2020-10 时只有两个完整月
    got = select(v, "2021-06", enter=2, leave=3)
    assert got["A"] == months("2020-04", "2021-06")  # 2021-04 时第 3 名：不进前 2，但还没掉出前 3
    assert got["B"] == months("2020-04", "2021-01")  # 第 3 名留着；下市以后的月份没有
    assert got["C"] == months("2020-10", "2021-03")  # 掉到第 4，移出
    assert got["D"] == got["NEW"] == months("2021-04", "2021-06")


def test_the_committed_list_is_well_formed():
    doc = json.loads((Path(__file__).parents[2] / "config/universe.json").read_text())
    assert {"BTCUSDT", "ETHUSDT"} <= set(doc["members"])
    for spans in doc["members"].values():
        assert spans == sorted(set(spans)) and spans[-1] <= doc["rule"]["last"]
