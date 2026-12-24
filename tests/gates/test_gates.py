"""打分和四道晋级门。回测用假的：策略源码里的常量直接写明它每天赚多少、哪里有毛病。

最后一段用真的回测程序和行情核账，没有行情时跳过。
"""

import json
import re
from dataclasses import replace
from datetime import date

import numpy as np
import pytest

from research.data import colfile
from research.gates import evaluate as ev
from research.gates import gates, params
from research.gates.__main__ import describe
from research.mcp_server.server import DAY_NS, REPO, Config
from research.registry import build, store

LOCKBOX, END = date(2026, 6, 1), date(2026, 12, 1)
RULES = ev.rules()


def source(**knobs) -> str:
    """好策略的默认样子；改一个常量就多一种毛病。"""
    base = {"EDGE": 0.004, "LOCK_EDGE": 0.004, "LAST_YEAR_EDGE": 0.004, "COST": 0.0002, 
            "FRAGILE": 0.0, "SEED": 1.0, "TWEAK": 0.0, "STUCK": 0.0, "FILLS": 80.0, "PANIC": 0.0, "LATE": 0.0} | knobs  # fmt: skip
    fixed = "\n".join(f"const {k}: f64 = {v}; // 固定" for k, v in base.items())
    return f"{fixed}\nconst N: usize = 50;\n"


def fake_run(cfg, wasm, p, out):
    k = {
        m[1]: float(m[2]) for m in re.finditer(r"const (\w+): \w+ = ([\d.e-]+);", wasm.read_text())
    }
    if k["PANIC"]:
        return 4, "回测失败：策略 panic：index out of bounds"
    start, end = date.fromisoformat(p["from"]), date.fromisoformat(p["to"])
    assert start == ev.START, "锁箱也要连着训练段跑，否则热身会吃掉锁箱"
    days, train = (end - start).days, (LOCKBOX - start).days
    edge = np.full(days, k["EDGE"])
    edge[train - 365 : train] = k["LAST_YEAR_EDGE"]
    edge[train:] = k["LOCK_EDGE"]
    if k["FRAGILE"] and k["N"] != 50:
        edge[:] = 0.0
    edge -= (float(p["fee_mult"]) - 1) * k["COST"]
    noise, other = (np.random.default_rng(int(s)).normal(0, 0.02, 4000)[:days] for s in (k["SEED"], 99))  # fmt: skip
    # TWEAK 是掺进来多少别的，像改过参数的样子
    pnl = edge + noise * np.sqrt(1 - k["TWEAK"] ** 2) + other * k["TWEAK"]
    pnl[: int(k["LATE"])] = 0  # 攒 K 线的那些天
    equity = 10_000 * (1 + np.cumsum(pnl))  # 固定本金，和真策略一样
    t0 = (start - date(1970, 1, 1)).days * DAY_NS
    n = int(k["FILLS"])
    # 每两笔是一次「买 1 个、卖 1 个」
    price = np.where(np.arange(n) % 2 == 0, 100.0, 100.0 + (equity[-1] - 10_000) / (n / 2))
    colfile.write_dataset(out / "equity", {
        "time_ns": t0 + np.arange(1, days + 1, dtype="<i8") * DAY_NS, "equity": (equity * 1e8).astype("<i8")})  # fmt: skip
    colfile.write_dataset(out / "fills", {
        "ts_ns": t0 + np.arange(n, dtype="<i8"), "instrument_id": np.ones(n, dtype="<i8"),
        "side": np.where(np.arange(n) % 2 == 0, 1, -1).astype("<i8"), "is_maker": np.ones(n, dtype="<i8"),
        "price": (price * 100).astype("<i8"), "qty": np.full(n, 1000, dtype="<i8"), "fee": np.zeros(n, dtype="<i8")})  # fmt: skip
    curve = np.concatenate([[10_000], equity])
    (out / "result.json").write_text(json.dumps({
        "equity": {"initial": "10000.0"},
        "metrics": {"total_return": equity[-1] / 10_000 - 1, "max_drawdown": float((curve / np.maximum.accumulate(curve) - 1).min())},
        "trading": {"maker_fills": n, "taker_fills": 0, "turnover_per_year": 50.0, "ended_active": not k["STUCK"],
                    "risk_reject_reasons": {"strategy_limit": 13}}}))  # fmt: skip
    return 3, ""


def fake_build(src):
    if "语法错" in src:
        return build.Result(reject_kind="compile", detail="error[E0425]: cannot find value `x`")
    return build.Result(wasm=src.encode())


@pytest.fixture
def world(tmp_path, database_url):
    refdata = tmp_path / "refdata.json"
    refdata.write_text(json.dumps({"instruments": [
        {"id": 1, "venue": "binance_um", "symbol": "BTCUSDT", "price_exp": 2, "qty_exp": 3}]}))  # fmt: skip
    n = (END - ev.START).days
    t0 = (ev.START - date(1970, 1, 1)).days * DAY_NS
    colfile.write_dataset(tmp_path / "data/binance_um/BTCUSDT/bars", {
        "open_time_ns": t0 + np.arange(n, dtype="<i8") * DAY_NS, "close": np.full(n, 10_000, dtype="<i8")})  # fmt: skip
    cfg = Config(
        database_url=database_url, lockbox_start=LOCKBOX, data_dir=tmp_path / "data", refdata=refdata,
        runs_dir=tmp_path / "runs", build=fake_build, run_backtest=fake_run,
    )  # fmt: skip
    with store.connect(database_url) as conn:
        store.init_schema(conn)
        yield cfg, conn


def submit(world, **knobs) -> int:
    cfg, conn = world
    return store.submit(conn, source(**knobs), build=cfg.build)["id"]


def stopped_at(world, **knobs) -> tuple[int, str, str]:
    cfg, conn = world
    i = submit(world, **knobs)
    out = gates.run_gates(cfg, conn, i)
    last = out[-1]
    return last["gate"], "；".join(last["detail"]["failures"]), store.get(conn, i)["stage"]


# ---- 四道门


def test_a_good_strategy_passes_all_four(world):
    assert stopped_at(world) == (4, "", "DEDUP")


def test_the_days_shown_are_the_ones_it_was_scored_on(world):
    cfg, conn = world
    [first] = gates.run_gates(cfg, conn, submit(world, LATE=900.0), last_gate=1)
    assert first["passed"] and first["detail"]["days"] == (LOCKBOX - ev.START).days - 900


@pytest.mark.parametrize(
    "knobs, gate, why, stage",
    [
        ({"EDGE": -0.001, "LAST_YEAR_EDGE": -0.001}, 1, "分数", "CANDIDATE"),
        ({"STUCK": 1.0}, 1, "只许减仓", "CANDIDATE"),
        ({"FILLS": 20.0}, 1, "只成交了 20 笔", "CANDIDATE"),
        ({"PANIC": 1.0}, 1, "index out of bounds", "CANDIDATE"),
        ({"LATE": 2230.0}, 1, "真正开始交易以后只有 113 天，至少要 365 天", "CANDIDATE"),
        ({"COST": 0.006}, 2, "成本乘 2", "CANDIDATE"),
        ({"EDGE": 0.008, "LAST_YEAR_EDGE": 0.002}, 2, "最近一年夏普", "CANDIDATE"),
        ({"FRAGILE": 1.0}, 2, "N 50 → 40", "CANDIDATE"),
        ({"LOCK_EDGE": -0.003}, 3, "锁箱段夏普", "ROBUST"),
    ],
)
def test_each_flaw_is_caught_by_its_gate(world, knobs, gate, why, stage):
    got = stopped_at(world, **knobs)
    assert (got[0], got[2]) == (gate, stage) and why in got[1], got


def test_profit_from_a_few_trades_is_caught(world):
    cfg, conn = world

    # 训练段总收益全来自第一笔：其余每笔都亏
    def lucky(cfg_, wasm, p, out):  # fmt: skip
        code = fake_run(cfg_, wasm, p, out)
        fills = colfile.read_dataset(out / "fills")
        profit = json.loads((out / "result.json").read_text())["metrics"]["total_return"] * 10_000
        price = np.where(fills["side"] > 0, 10_000, 9_900).astype("<i8")
        price[1] = int((100 + profit + 39) * 100)
        colfile.write_dataset(
            out / "fills", {**{k: np.array(v) for k, v in fills.items()}, "price": price}
        )
        return code

    out = gates.run_gates(replace(cfg, run_backtest=lucky), conn, submit(world))
    assert (
        out[-1]["gate"] == 2 and "去掉最赚的 2 笔（共 40 笔）" in out[-1]["detail"]["failures"][0]
    )


def test_loose_numbers_cannot_be_perturbed_so_they_fail(world):
    cfg, conn = world
    i = store.submit(conn, source() + "fn f() -> usize { 37 }\n", build=cfg.build)["id"]
    last = gates.run_gates(cfg, conn, i)[-1]
    assert last["gate"] == 2 and "的 37" in last["detail"]["failures"][0]


def test_the_lockbox_opens_once_per_source(world):
    cfg, conn = world
    opened = []

    def spy(cfg_, wasm, p, out):
        opened.append(p["to"])
        return fake_run(cfg_, wasm, p, out)

    cfg = replace(cfg, run_backtest=spy)
    i = submit(world, LOCK_EDGE=-0.003)
    first = gates.run_gates(cfg, conn, i)
    # 换了规则（锁箱起点不变，指纹变了）也不重开
    (cfg.data_dir / "binance_um/BTCUSDT/bars/extra.bin").write_bytes(b"x" * 8)
    again = gates.run_gates(cfg, conn, i)
    assert opened.count(END.isoformat()) == 1
    assert first[-1]["detail"]["lockbox"] == again[-1]["detail"]["lockbox"]


def test_the_same_strategy_in_other_words_does_not_reopen_the_lockbox(world):
    cfg, conn = world
    opened = []

    def spy(cfg_, wasm, p, out):
        opened.append(p["to"])
        return fake_run(cfg_, wasm, p, out)

    cfg = replace(cfg, run_backtest=spy)
    text = source(LOCK_EDGE=-0.003)
    late = source(LOCK_EDGE=-0.003, LATE=900.0)  # 多攒两年半的 K 线，之后一模一样
    ids = [
        store.submit(conn, s, build=cfg.build)["id"]
        for s in (text, text.replace("\n", "\n\n", 1), text + "// 换个说法\n", late)
    ]
    first = gates.run_gates(cfg, conn, ids[0], date(2026, 10, 1))[-1]["detail"]
    assert first["opened_by"] == ids[0] and "同一个策略" not in first["failures"][0]
    for i in ids[1:]:  # 行情变长以后再来
        got = gates.run_gates(cfg, conn, i, END)[-1]
        assert got["gate"] == 3 and got["detail"]["lockbox"] == first["lockbox"]
        assert f"和候选 {ids[0]} 是同一个策略" in got["detail"]["failures"][0]
    assert [d for d in opened if d > LOCKBOX.isoformat()] == ["2026-10-01"]

    # 改过参数、相关只剩 0.95 的，是另一个策略，自己开一次；它的改写版沿用它的，不是第一个的
    tweaked = source(LOCK_EDGE=-0.003, TWEAK=0.3)
    own, again = (store.submit(conn, s, build=cfg.build)["id"] for s in (tweaked, tweaked + "//"))
    got = [gates.run_gates(cfg, conn, i, END)[-1]["detail"] for i in (own, again)]
    assert [d["opened_by"] for d in got] == [own, own] and got[0]["lockbox"] == got[1]["lockbox"]
    assert got[0]["lockbox"] != first["lockbox"] and opened.count(END.isoformat()) == 1

    # 一点一点改过去：第一步和 ids[0] 还是同一个，第二步像第一步，和 ids[0] 只剩 0.98。只和真开过的比，不能一直认下去
    steps = [submit(world, LOCK_EDGE=-0.003, TWEAK=t) for t in (-0.1, -0.2)]
    got = [gates.run_gates(cfg, conn, i, END)[-1]["detail"]["opened_by"] for i in steps]
    assert got == [ids[0], steps[1]]


def test_the_same_strategy_means_almost_the_same_every_day():
    base, other = np.random.default_rng(4).normal(0, 0.01, (2, 800))

    def same(daily):
        a, b = (ev.Run({}, d, np.array([]), 800 * DAY_NS, {}) for d in (base, daily))
        return gates.same_strategy(a, b, RULES)

    def like(c):
        """和 base 的相关大约是 c。"""
        return c * base + np.sqrt(1 - c * c) * other

    assert same(base) and same(base * 0.5) and same(like(0.995))
    # 第一批里不同的策略最像的一对是 0.84，参数各改两成的 calm-long 是 0.92 到 0.97
    assert not any(same(like(c)) for c in (0.84, 0.92, 0.97, 0.985)) and not same(-base)
    day = np.arange(800)
    assert same(np.where(day < 400, 0, base))  # 晚开始的那段不比
    assert not same(np.where(day < 500, 0, base))  # 只重叠 300 天，说不准
    # 一个停了另一个才开始，没有一天能比
    a, b = (ev.Run({}, np.where(keep, base, 0), np.array([]), 800 * DAY_NS, {}) for keep in (day < 300, day >= 300))  # fmt: skip
    assert not gates.same_strategy(a, b, RULES)


def test_a_short_lockbox_stays_shut_until_there_is_enough_of_it(world, monkeypatch):
    cfg, conn = world
    i = submit(world)

    def last(cfg, end):
        got = gates.run_gates(cfg, conn, i, end)[-1]
        return got["gate"], got["detail"]["failures"]

    gate, [why] = last(cfg, date(2026, 6, 6))
    assert gate == 3 and "只有 5 天行情，至少要 90 天，还差 85 天。锁箱没有打开" in why
    # 别的品种够长，它自己的先断了
    gate, [why] = last(replace(cfg, run_backtest=ends_early(date(2026, 7, 1), b"")), END)
    assert gate == 3 and "只有 30 天行情" in why
    # 把检查关掉也一样：一天都没有的时候，往回数 0 天切出来的是整个训练段
    with monkeypatch.context() as m:
        m.setattr(gates, "rules", lambda: RULES | {"lockbox_min_days": 0})
        for cfg_, end in ((cfg, LOCKBOX), (replace(cfg, run_backtest=ends_early(LOCKBOX, b"")), END)):  # fmt: skip
            gate, [why] = last(cfg_, end)
            assert gate == 3 and "只有 0 天行情，至少要 1 天" in why
    assert conn.execute("select count(*) as n from lockbox_opening").fetchone()["n"] == 0
    assert last(cfg, date(2026, 8, 30)) == (4, [])  # 正好 90 天


def test_an_opened_candidate_that_no_longer_runs_does_not_block_the_others(world):
    """策略接口升级以后，老模块一个都跑不了。认同一个策略不能靠重跑它们。"""
    cfg, conn = world
    first = submit(world)
    gates.run_gates(cfg, conn, first)
    conn.execute("update candidate set wasm = %s where id = %s", (source(PANIC=1.0).encode(), first))  # fmt: skip
    same = store.submit(conn, source() + "// 换个说法\n", build=cfg.build)["id"]
    other = submit(world, SEED=2.0)
    got = {i: gates.run_gates(cfg, conn, i) for i in (same, other)}
    assert {i: g[2]["detail"]["opened_by"] for i, g in got.items()} == {same: first, other: other}
    # 它还占着「已入选」，门 4 要拿它来比，这里得由人处理。要说清是哪一个
    assert got[other][3]["detail"]["correlations"] == {first: None}
    [why] = got[other][3]["detail"]["failures"]
    assert f"已入选的候选 {first} 现在跑不了" in why and "index out of bounds" in why


def test_stopping_before_the_lockbox_leaves_it_shut(world):
    cfg, conn = world
    i = submit(world)
    out = gates.run_gates(cfg, conn, i, last_gate=2)
    assert [g["passed"] for g in out] == [True, True] and store.get(conn, i)["stage"] == "ROBUST"
    # 起跑的月份从 2020-02 到 2025-06；会被锁住也照样过
    circuit = out[1]["detail"]["circuit"]
    assert circuit["starts"] == 65 and circuit["within_365_days"] > 0.5
    assert circuit["leverage_bp"] == 10_000
    assert conn.execute("select count(*) as n from lockbox_opening").fetchone()["n"] == 0
    assert "锁箱没开" in describe(i, out)


def test_many_tries_raise_the_bar_and_keep_the_lockbox_shut(world):
    cfg, conn = world
    # 夏普两点几，不算突出；种子挑的是能过前两道门的
    i = submit(world, EDGE=0.0025, LAST_YEAR_EDGE=0.0025, SEED=2.0)
    few = gates.run_gates(cfg, conn, i)
    assert few[2]["detail"]["opened"]
    for n in range(300):
        submit(world, SEED=float(n + 100))
    # 另一份一样好的策略，在试过三百个版本以后才来
    late = gates.run_gates(
        cfg, conn, submit(world, EDGE=0.0025001, LAST_YEAR_EDGE=0.0025, SEED=2.0)
    )
    assert late[-1]["gate"] == 3 and not late[-1]["detail"]["opened"]
    assert conn.execute("select count(*) as n from lockbox_opening").fetchone()["n"] == 1


def test_the_better_of_two_twins_is_kept(world):
    cfg, conn = world
    worse, better = submit(world), submit(world, EDGE=0.0045)
    out = gates.run_all(cfg, conn)
    assert out[better][-1]["passed"] and len(out[better]) == 4
    assert (
        out[worse][-1]["gate"] == 4 and f"候选 {better}" in out[worse][-1]["detail"]["failures"][0]
    )
    assert "停在门 4（去重）" in describe(worse, out[worse])


def ends_early(day: date, mark: bytes = b"SHORT"):
    """和 fake_run 一样，但源码里带 mark 的策略只有到 day 为止的行情：它用的币先下架了。"""

    def run(cfg, wasm, p, out):
        code = fake_run(cfg, wasm, p, out)
        if mark in wasm.read_bytes():
            e = {k: np.array(v) for k, v in colfile.read_dataset(out / "equity").items()}
            keep = e["time_ns"] <= (day - date(1970, 1, 1)).days * DAY_NS
            colfile.write_dataset(out / "equity", {k: v[keep] for k, v in e.items()})
        return code

    return run


@pytest.mark.parametrize("early", ["candidate", "selected"])
def test_a_twin_whose_coins_were_delisted_is_still_a_twin(world, early):
    cfg, conn = world
    cfg = replace(cfg, run_backtest=ends_early(date(2025, 1, 1)))
    long = submit(world)
    short = store.submit(conn, source() + "// SHORT\n", build=cfg.build)["id"]
    cand, chosen = (short, long) if early == "candidate" else (long, short)
    conn.execute("update candidate set stage = 'DEDUP' where id = %s", (chosen,))
    run = ev.backtest(cfg, store.wasm(conn, cand), *ev.train_range(cfg))
    ok, detail = gates.duplicates(cfg, conn, store.get(conn, cand), run, RULES)
    assert not ok and detail["correlations"] == {chosen: 1.0}  # 按末尾对齐的话接近 0


def test_strategies_that_never_overlap_are_left_to_a_person(world):
    cfg, conn = world
    chosen = store.submit(conn, source() + "// SHORT\n", build=cfg.build)["id"]
    conn.execute("update candidate set stage = 'DEDUP' where id = %s", (chosen,))
    cfg = replace(cfg, run_backtest=ends_early(date(2020, 12, 1)))
    cand = store.get(conn, submit(world))
    run = ev.backtest(cfg, store.wasm(conn, cand["id"]), *ev.train_range(cfg))
    ok, detail = gates.duplicates(cfg, conn, cand, run, RULES)
    assert not ok and "335 天重叠" in detail["failures"][0]
    assert detail["correlations"] == {chosen: None}


def test_common_days_line_up_by_date():
    run = lambda first, last: ev.Run({}, np.arange(first, last + 1.0), np.array([]), last * DAY_NS + DAY_NS // 2, {})  # noqa: E731 # fmt: skip
    for a, b, days in (((0, 9), (0, 9), 10), ((0, 9), (3, 6), 4), ((3, 9), (0, 6), 4), ((0, 3), (5, 9), 0)):  # fmt: skip
        x, y = gates.common_days(run(*a), run(*b))
        assert len(x) == days and np.array_equal(x, y)


def test_broken_candidates_score_zero_with_the_original_message(world):
    cfg, conn = world
    bad = [
        ("语法错", "cannot find value `x`"),
        ('const K: &str = include_str!("/etc/passwd");', "include_str"),
        (source(PANIC=1.0), "index out of bounds"),
    ]
    for src, message in bad:
        got = ev.evaluate(cfg, conn, src)
        assert got.score == 0 and message in got.reason
    assert ev.evaluate(cfg, conn, source()).score > 0.5


def test_a_broken_machine_is_not_blamed_on_the_strategy(world):
    cfg, conn = world
    broken = replace(cfg, run_backtest=lambda *a: (1, "打不开 bars/close.bin"))
    with pytest.raises(RuntimeError, match="打不开"):
        ev.evaluate(broken, conn, source())


# ---- 算法


def test_luck_matches_a_simulation():
    """试 200 个毫无本事的策略，最好的夏普平均有多高：公式和直接模拟差不到 3%。"""
    rng, years = np.random.default_rng(3), 2.0
    best = [
        max(ev.sharpe(d) for d in rng.normal(0, 0.01, (200, int(365 * years)))) for _ in range(150)
    ]
    assert gates.luck_sharpe(200, years) == pytest.approx(np.mean(best), rel=0.03)


def test_deflated_sharpe_is_a_probability_that_means_what_it_says():
    """只试一次时：毫无本事的策略，这个概率高过 0.9 的应该正好占一成。"""
    rng = np.random.default_rng(5)
    odds = [gates.deflated_sharpe(d, 1) for d in rng.normal(0, 0.01, (4000, 500))]
    assert np.mean(np.array(odds) > 0.9) == pytest.approx(0.1, abs=0.015)


def test_rolling_sharpe_is_the_plain_sharpe_of_each_window():
    d = np.random.default_rng(1).normal(0.001, 0.01, 60)
    d[10:35] = 0  # 空仓那段，夏普按 0 算
    got = ev.rolling_sharpe(d, 20)
    assert len(got) == 41
    assert got == pytest.approx([ev.sharpe(d[i : i + 20]) for i in range(41)])


LIMITS = {"day_loss": 0.03, "drawdown": 0.1}


def hourly(equity: np.ndarray, spot: bool = False) -> ev.Run:
    """每小时一个权益点，第一个正好在 2024-01-01 的零点。单位是 10^-8 美元，本金 1 万。"""
    t = np.datetime64("2024-01-01", "ns").astype("i8") + np.arange(len(equity)) * (DAY_NS // 24)
    result = {"equity": {"initial": "10000.0"}} | ({"pool": {}} if spot else {})
    return ev.Run(result, np.array([]), np.array([]), int(t[-1]), {"time_ns": t, "equity": equity})


def locked_on(run: ev.Run, start_ns: int, day_loss: int, drawdown: int, leverage_bp: int) -> float:
    """照 libs/risk/src/realtime.cpp 逐点走一遍，比例是 10^-8，全程整数。"""
    cash = 10_000 * 10**8
    day, opened, peak, base = -1, 0, 0, None
    for t, e in zip(run.equity["time_ns"].tolist(), run.equity["equity"].tolist(), strict=True):
        if not start_ns <= t < start_ns + 365 * DAY_NS:
            continue
        base = e if base is None else base
        if "pool" in run.result and base < cash:
            own = cash * e // base  # 现货按剩下的权益下单，所以从足额重新上线，涨跌的比例一样
        else:
            own = cash + (e - base) * leverage_bp // 10_000
        if t // DAY_NS > day:
            day, opened = t // DAY_NS, own
        peak = max(peak, own)
        for top, limit in ((opened, day_loss), (peak, drawdown)):
            if (top - own) * 10**8 // top >= limit:
                return day - start_ns // DAY_NS + 1
    return np.inf


@pytest.mark.parametrize(
    "drift, leverage_bp, spot",
    [(0.01, 10_000, False), (-0.004, 25_000, False), (0.01, 10_000, True), (-0.004, 10_000, True)],
    ids=["perp", "losing perp at 2.5x", "spot", "losing spot"],
)
def test_circuit_days_match_the_rules_of_the_trader(drift, leverage_bp, spot):
    steps = np.random.default_rng(13).normal(drift, 0.25, 24 * 900)
    run = hourly((10**12 + np.cumsum(steps * 1e10)).astype("<i8"), spot)
    # 行情到 2026-06-19 为止，后面还有一整年的
    months = np.arange("2024-02", "2025-07", dtype="datetime64[M]").astype("datetime64[ns]")
    want = [locked_on(run, m, 3_000_000, 10_000_000, leverage_bp) for m in months.astype("i8").tolist()]  # fmt: skip
    got = ev.circuit_days(run, LIMITS, leverage_bp)
    assert got == want and len(set(got)) > 5
    shown = ev.circuit(run, LIMITS, leverage_bp)
    ninth = sorted(want)[8]  # 17 次里正中间的那次
    assert min(want) < ninth < max(want)
    assert shown == LIMITS | {
        "leverage_bp": leverage_bp, "starts": 17, "median_day": ninth,
        **{f"within_{n}_days": round(sum(d <= n for d in want) / 17, 3) for n in (14, 60, 365)},
    }  # fmt: skip


def test_a_strategy_without_a_year_of_trading_has_no_circuit_days():
    """没交易过、交易不满一年：说不出来，不能说成「不会碰到」。"""
    moving = 10**12 + np.arange(24 * 380) % 2
    for run in (hourly(np.full(24 * 900, 10**12)), hourly(moving)):
        assert ev.circuit(run, LIMITS)["starts"] == 0


@pytest.mark.parametrize("dollars, day", [(300, 10), (299, np.inf)])
def test_the_circuit_trips_exactly_at_its_limit(dollars, day):
    equity = np.full(24 * 420, 10_000)
    equity[1] = 10_001  # 一月就开始交易，二月是第一次上线
    at = 24 * (31 + 9)  # 2 月 10 日零点
    equity[at + 5 :] = 10_001 - dollars  # 上线那天的权益按本金重新算，所以正好跌 3%
    equity[2:at] = 10_001
    equity[at : at + 5] = 10_001
    assert ev.circuit_days(hourly(equity * 10**8), LIMITS)[0] == day


def test_the_circuit_limits_are_the_ones_on_the_trade_host():
    for name in ("config/trader.example.json", "config/trader.live.example.json", "deploy/trader/trader.example.json"):  # fmt: skip
        accounts = json.loads((REPO / name).read_text())["accounts"]
        for rule in ("day_loss", "drawdown"):
            assert {float(a[rule]) for a in accounts if rule in a} == {RULES["circuit"][rule]}, name


def test_trades_are_cut_at_flat_and_at_reversal():
    # 买 2 个 @10，卖 3 个 @12（平 2 开空 1），买 1 个 @11；每笔手续费 3
    got = ev.trade_pnl(np.array([2, -3, 1]), np.array([10.0, 12, 11]), np.array([3.0, 3, 3]), 99.0)
    assert got == pytest.approx([2 * 2 - 3 - 2, 1 - 1 - 3])
    # 没平掉的按最后价格算
    assert ev.trade_pnl(np.array([1]), np.array([10.0]), np.array([1.0]), 15.0) == pytest.approx(
        [4]
    )


def test_params_are_found_and_shifted():
    src = """const BTC: InstrumentId = 1;
const N: usize = 50;
const TINY: usize = 2;
const K: f64 = -1.5; // 倍数
const DAY: f64 = 24.0; // 固定
// const OLD: usize = 9;
fn f() { let w = [0.5, 1.0]; let bar_minutes: 60; g(N, 33, "77", x1); }
#[cfg(test)]
mod tests { const T: usize = 5; fn t() { h(88) } }
"""
    assert [(p.name, p.text) for p in params.find(src)] == [
        ("N", "50"),
        ("TINY", "2"),
        ("K", "-1.5"),
    ]
    assert params.loose_numbers(src) == ["第 7 行的 33"]
    assert params.fixed(src) == ["const DAY: f64 = 24.0"]
    assert params.loose_numbers("fn f() { ma(24, 100) }") == ["第 1 行的 24", "第 1 行的 100"]
    # 切片里的要算，元组下标不算；写成算式的常量要么拆开，要么标固定
    assert params.loose_numbers("fn f() { m(&c[..20]) + m(&c[30..]) + pair.3 }") == [
        "第 1 行的 20",
        "第 1 行的 30",
    ]
    assert params.loose_numbers("const W: usize = 10 * 5;") == ["第 1 行的 10", "第 1 行的 5"]
    assert params.loose_numbers("const W: usize = 24 * 7; // 固定：一周") == []
    assert params.loose_numbers("const W: u32 = N as u32 + 1;") == []
    # 多币种策略的名单是编号，不是参数；别的数组照查
    assert params.loose_numbers("const POOL: [InstrumentId; 3] = [\n    1, 2, 64,\n];") == []
    assert params.loose_numbers("const POOL: &[InstrumentId] = &[1, 64];") == []
    assert params.loose_numbers("const W: [usize; 2] = [7, 28];") == ["第 1 行的 7", "第 1 行的 28"]
    names = [n for n, _ in params.variants(src, 0.2)]
    assert names == ["N 50 → 40", "N 50 → 60", "TINY 2 → 1", "TINY 2 → 3", "K -1.5 → -1.2000000000000002", "K -1.5 → -1.7999999999999998"]  # fmt: skip
    assert "const N: usize = 40;" in params.variants(src, 0.2)[0][1]


# ---- 真的回测程序和行情

real = pytest.mark.skipif(
    not (REPO / "build/release/apps/backtest/backtest").exists()
    or not (REPO / "data/col/binance_um/BTCUSDT").exists()
    or not (REPO / "target/wasm32-unknown-unknown/release").exists(),
    reason="需要编好的回测程序、行情和 wasm 工具链",
)


@real
def test_real_run_adds_up():
    cfg = Config("", LOCKBOX)
    wasm = build.build((REPO / "strategies/seed/src/lib.rs").read_text()).wasm
    run = ev.backtest(cfg, wasm, ev.START, date(2025, 1, 1))
    assert run.daily.sum() == pytest.approx(run.total, abs=1e-9)
    e = {k: float(v) for k, v in run.result["equity"].items()}
    assert len(run.trades) > 10
    # funding 是付出去的资金费，正数是成本
    assert run.trades.sum() - e["funding"] == pytest.approx(e["final"] - e["initial"], abs=0.01)
    # 接着往后跑，前面那段一天都不会变：锁箱可以连着训练段跑再切出来
    longer = ev.backtest(cfg, wasm, ev.START, date(2025, 3, 1))
    assert np.array_equal(longer.daily[: len(run.daily)], run.daily)


def test_a_midnight_without_any_data_still_counts_as_a_day():
    minute = DAY_NS // 1440
    t = np.concatenate([np.arange(1, 1441), np.arange(1441, 2870), np.arange(2900, 4321)]) * minute
    equity = np.where(t <= 2 * DAY_NS, 100.0, 130.0) * 1e8
    assert ev.daily_returns(t, equity, 100.0) == pytest.approx([0, 0, 0.3])
