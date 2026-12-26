"""公司行动表：推时刻、记版本、拿实际结算核对、导出。"""

import json
from datetime import UTC, date, datetime
from decimal import Decimal

import psycopg
import pytest

from research.events import actions
from research.events.actions import Inputs, Key, Version
from research.registry import store
from research.stocks import identity
from research.stocks.identity import Stock

RULES = json.loads((actions.CONFIG / "venue_rules.json").read_text(encoding="utf-8"))
MANUAL = json.loads((actions.CONFIG / "corp_actions.json").read_text(encoding="utf-8"))
NOW = datetime(2026, 12, 26, tzinfo=UTC)
STOCKS = {
    ("binance_um", "EWYUSDT"): Stock("EWY", "1", "EQUITY", "EWY US", ""),
    ("hyperliquid_xyz", "xyz:EWY"): Stock("EWY", "1", "EQUITY", "EWY US", ""),
    ("binance_um", "SQQQUSDT"): Stock("SQQQ", "1", "EQUITY", "SQQQ US", ""),
    ("binance_um", "SAMSUNGUSDT"): Stock("SMSN", "1", "KR_EQUITY", "005930 KS", ""),
    ("binance_um", "TENCENTUSDT"): Stock("0700", "1", "HK_EQUITY", "700 HK", ""),
    ("binance_um", "HK0700USDT"): Stock("0700", "", "HK_EQUITY", "700 HK", ""),
}


def at(text: str) -> datetime:
    return datetime.fromisoformat(f"2026-{text}:00+00:00")


def make(dividends=(), splits=(), special=(), events=(), strays=(), listed="01-01T00:00", through="12-26T00:00"):  # fmt: skip
    """拼一份原料。dividends 是 (代码, 除息日, 金额)，special 是 (合约, 时刻, 每股金额)。"""
    money = {"KS": "KRW", "HK": "HKD"}
    yahoo = {s.ticker: {"currency": money.get(s.ticker[-2:], "USD"), "dividends": [], "splits": []} for s in STOCKS.values()}  # fmt: skip
    for ticker, day, amount in dividends:
        yahoo[ticker]["dividends"].append([f"2026-{day}", amount])
    for ticker, day, new, old in splits:
        yahoo[ticker]["splits"].append([f"2026-{day}", new, old])
    ms = lambda text: int(at(text).timestamp() * 1000)  # noqa: E731
    binance = {s: {"listed_ms": ms(listed), "through_ms": ms(through), "special": [[ms(t) + 1001, str(-Decimal(a) / 100), "100"] for name, t, a in special if name == s]} for v, s in STOCKS if v == "binance_um"}  # fmt: skip
    fx = {"KRW": [["2026-06-01", "1500"], ["2026-09-25", "1400"], ["2026-09-29", "9"]], "HKD": [["2026-01-01", "7.8"]]}  # fmt: skip
    return Inputs(STOCKS, RULES, {"events": list(events), "strays": list(strays)}, {"stocks": yahoo, "fx": fx}, binance, {"xyz:EWY": ms(listed)})  # fmt: skip


@pytest.fixture
def conn(database_url):
    with store.connect(database_url) as c:
        store.init_schema(c)
        yield c


# ---- 时刻 ----

NY, SEOUL = "America/New_York", "Asia/Seoul"


@pytest.mark.parametrize(
    ("when", "market", "zone", "ex_date", "want"),
    [
        ("eve 20:00", "EQUITY", NY, "06-15", "06-15T00:00"),  # 周一除息，周日晚上就结
        ("eve 20:00", "EQUITY", NY, "03-09", "03-09T00:00"),  # 前一天刚进夏令时
        ("eve 20:00", "EQUITY", NY, "11-02", "11-02T01:00"),  # 前一天刚出夏令时
        ("ex 08:00", "KR_EQUITY", SEOUL, "09-29", "09-28T23:00"),
        ("last close", "EQUITY", NY, "11-20", "11-19T21:00"),
        ("last close", "EQUITY", NY, "11-30", "11-27T18:00"),  # 感恩节后的周五只开半天
        ("ex open", "EQUITY", NY, "11-20", "11-20T14:30"),
        ("ex open", "HK_EQUITY", "Asia/Hong_Kong", "09-03", "09-03T01:30"),  # 早上那一段
    ],
)
def test_local_times_become_utc(when, market, zone, ex_date, want):
    assert actions.moment(when, market, zone, date.fromisoformat(f"2026-{ex_date}")) == at(want)


def test_market_hours_are_only_guessed_where_we_have_them():
    with pytest.raises(ValueError, match="没有 JP_EQUITY 的交易时段"):
        actions.moment("last close", "JP_EQUITY", "Asia/Tokyo", date(2026, 9, 29))
    with pytest.raises(ValueError, match="不是 EQUITY 的交易日"):
        actions.moment("ex open", "EQUITY", NY, date(2026, 12, 25))


def test_named_contracts_and_hand_written_times_win():
    usual = actions.plan(RULES, "binance_um", "EWYUSDT", "EQUITY", Key("", "cash_dividend", date(2026, 12, 15)), {})  # fmt: skip
    assert usual["treatment"] == "special_funding"
    assert [usual[k] for k in ("reduce_only_at", "effective_at", "resume_at")] == [at("12-15T00:30"), at("12-15T01:00"), at("12-15T01:01")]  # fmt: skip
    leveraged = actions.plan(RULES, "binance_um", "SQQQUSDT", "EQUITY", Key("", "cash_dividend", date(2026, 12, 23)), {})  # fmt: skip
    assert (leveraged["treatment"], leveraged["reduce_only_at"]) == ("none", None)
    # 日股没有时段表，两个时刻都写了就用不着它
    mine = {"effective": "2026-09-28T06:35:00+00:00", "resume": "2026-09-28T07:30:00+00:00"}
    split = actions.plan(RULES, "hyperliquid_xyz", "xyz:KIOXIA", "JP_EQUITY", Key("", "split", date(2026, 9, 29)), mine)  # fmt: skip
    assert (split["effective_at"], split["resume_at"]) == (at("09-28T06:35"), at("09-28T07:30"))
    with pytest.raises(ValueError, match="还没有处理"):
        actions.plan(RULES, "binance_um", "EWYUSDT", "EQUITY", Key("", "split", date(2026, 4, 13)), {})  # fmt: skip


def test_exchange_rate():
    fx = {"KRW": [["2026-09-25", "1400"], ["2026-09-29", "9"]], "CNY": [["2026-01-01", "7"]], "HKD": [["2026-01-01", "7.8"]]}  # fmt: skip
    day = date(2026, 9, 28)
    assert actions.exchange_rate(fx, "USD", "1", day) == 1
    assert actions.exchange_rate(fx, "KRW", "1", day) == 1400  # 当天没有，用之前最近的，不用后来的
    assert actions.exchange_rate(fx, "HKD", "", day) == 1  # 价格就是港币数
    assert actions.exchange_rate(fx, "CNY", "", day) == Decimal(7) / Decimal("7.8")
    with pytest.raises(ValueError, match="没有 KRW"):
        actions.exchange_rate(fx, "KRW", "1", date(2026, 9, 1))


# ---- 版本 ----


def versions(conn) -> list[tuple]:
    rows = conn.execute("select * from corp_action order by figi, ex_date, version").fetchall()
    return [(str(r["amount"]), r["known_at"], r["status"]) for r in rows]


def test_versions_are_only_added_when_something_changed(conn):
    ex_at, later = at("12-15T01:00"), datetime(2027, 1, 5, tzinfo=UTC)
    for amount in ("16.08", "16.08", "16.0800"):
        actions.fill(conn, make([("EWY US", "12-15", amount)]), NOW)
    assert versions(conn) == [("16.08", ex_at, "unverified")]  # 头一次：当作除息那一刻才知道
    actions.fill(conn, make([("EWY US", "12-15", "16.09")]), NOW)
    actions.fill(conn, make([("EWY US", "12-15", "16.08")]), later)
    assert versions(conn)[1:] == [("16.09", NOW, "unverified"), ("16.08", later, "unverified")]


def test_hand_written_versions_go_on_top(conn):
    """雅虎的先进了库，后来人补了两版：整串接在后面。除息前能看到的是预估数。"""
    actions.fill(conn, make([("EWY US", "12-15", "16.082")]), NOW)
    event = {
        "ticker": "EWY US", "kind": "cash_dividend", "ex_date": "2026-12-15", "currency": "USD",
        "versions": [
            {"amount": "12.4620", "estimated": True, "known": "2026-12-14T13:03:04+00:00", "source": "a"},
            {"amount": "16.0816", "known": "2026-12-15T00:00:42+00:00", "source": "b"},
        ],
    }  # fmt: skip
    for _ in range(2):
        assert actions.fill(conn, make([("EWY US", "12-15", "16.082")], events=[event]), NOW) == []
    assert [v[0] for v in versions(conn)] == ["16.082", "12.4620", "16.0816"]
    got = actions.export(conn)[0]["versions"]

    def seen(when: datetime) -> str | None:
        known = [v["amount"] for v in got if v["known_ns"] <= when.timestamp() * 1e9]
        return known[-1] if known else None

    assert seen(at("12-14T13:00")) is None
    assert seen(at("12-14T20:00")) == "12.46200000"
    assert seen(at("12-15T00:30")) == seen(NOW) == "16.08160000"


def test_finding_out_when_it_was_announced_adds_a_version(conn):
    """金额没变，只是查到了公布时间，也要记：早几天就能看到它了。"""
    dividend = [("EWY US", "12-15", "16.08")]
    actions.fill(conn, make(dividend), NOW)
    event = {"ticker": "EWY US", "kind": "cash_dividend", "ex_date": "2026-12-15", "currency": "USD", "versions": [{"amount": "16.08", "known": "2026-12-10T00:00:00+00:00", "source": "a"}]}  # fmt: skip
    actions.fill(conn, make(dividend, events=[event]), NOW)
    assert [v[1] for v in versions(conn)] == [at("12-15T01:00"), at("12-10T00:00")]


def test_several_versions_all_need_a_time():
    event = {"ticker": "EWY US", "kind": "cash_dividend", "ex_date": "2026-12-15", "currency": "USD", "versions": [{"amount": "1", "source": "a"}, {"amount": "2", "source": "b"}]}  # fmt: skip
    with pytest.raises(ValueError, match="都要写 known"):
        actions.from_manual(make(events=[event]))


# ---- 填表时的问题 ----


def test_contracts_listed_later_are_left_out(conn):
    dividend = [("EWY US", "12-15", "16.08")]
    assert actions.fill(conn, make(dividend, listed="12-15T01:01"), NOW) == []
    assert actions.export(conn) == []
    actions.fill(conn, make(dividend, listed="12-15T00:59"), NOW)
    assert [a["symbol"] for a in actions.export(conn)] == ["EWYUSDT", "xyz:EWY"]


def test_what_fill_complains_about(conn):
    def event(ticker, day, kind="cash_dividend", **more):
        return {"ticker": ticker, "kind": kind, "ex_date": f"2026-{day}", "currency": "USD", **more}

    def said(**kw) -> list[tuple]:
        return [(f.symbol, f.what) for f in actions.fill(conn, make(**kw), NOW)]

    wrong = [{"amount": "12", "source": "x"}]
    assert said(splits=[("EWY US", "11-20", 8, 1)]) == [("EWYUSDT", "拆股要手工补上公布时间和停盘时刻")]  # fmt: skip
    assert said(dividends=[("EWY US", "12-15", "16")], events=[event("EWY US", "12-15", versions=wrong)]) == [("EWYUSDT", "手工写的 12 和雅虎的 16 对不上")]  # fmt: skip
    assert said(dividends=[("EWY US", "12-15", "16")], events=[event("EWY US", "12-15", versions=wrong, yahoo="16")]) == []  # fmt: skip
    # 看过的是另一个数，说明雅虎又改了，要再看一眼
    assert len(said(dividends=[("EWY US", "12-15", "17")], events=[event("EWY US", "12-15", versions=wrong, yahoo="16")])) == 1  # fmt: skip
    assert said(events=[event("EWY US", "12-15")]) == [("EWYUSDT", "手工那份没写金额，雅虎也没有")]
    assert said(dividends=[("EWY US", "12-15", "16")], events=[event("EWY US", "12-15", contracts={"EWTUSDT": {}})]) == [("EWTUSDT", "手工写了它，但它不是这只正股的合约")]  # fmt: skip
    twice = [event("EWY US", "12-15"), event("EWY US", "12-15")]
    with pytest.raises(ValueError, match="写了两遍"):
        said(events=twice)


# ---- 核对 ----


def test_settlements_fall_into_the_right_bins(conn):
    dividends = [
        ("EWY US", "06-15", "0.50"),  # 该结没结
        ("EWY US", "09-15", "0.50"),  # 对得上
        ("EWY US", "12-15", "0.349"),  # 结多了一倍，人写过说明
        ("EWY US", "12-28", "1"),  # 还没到时候
        ("SQQQ US", "12-23", "0.8"),  # 规则说不结
        ("SQQQ US", "09-23", "0.8"),  # 规则说不结，却结了
        ("005930 KS", "09-29", "4500"),  # 按 1400 折算，对得上
    ]
    special = [
        ("EWYUSDT", "09-15T00:00", "0.501"), ("EWYUSDT", "12-15T01:00", "0.7105"), ("SQQQUSDT", "09-23T00:00", "0.8"),
        ("SAMSUNGUSDT", "09-28T23:00", "3.2143"), ("SAMSUNGUSDT", "12-14T23:00", "0.1"), ("TENCENTUSDT", "12-15T01:00", "0.16"),
    ]  # fmt: skip
    note = {"ticker": "EWY US", "kind": "cash_dividend", "ex_date": "2026-12-15", "contracts": {"EWYUSDT": {"note": "按预估数结的"}}}  # fmt: skip
    stray = {"symbol": "TENCENTUSDT", "day": "2026-12-15", "note": "没查到来由"}
    inputs = make(dividends, special=special, events=[note], strays=[stray])
    assert actions.fill(conn, inputs, NOW) == []
    count, findings = actions.settle(conn, inputs)
    assert count == {"结了，对得上": 2, "规则说不结，也没结": 1, "还没到时候": 1}
    assert {(f.symbol, str(f.day)[5:], f.what, f.note) for f in findings} == {
        ("EWYUSDT", "06-15", "该结没结", None),
        ("EWYUSDT", "12-15", "结了，但金额差 +103.6%", "按预估数结的"),
        ("SQQQUSDT", "09-23", "规则说不结，却结了 0.8000", None),
        ("SAMSUNGUSDT", "12-14", "结了 0.1000，但查不到正股的分红", None),
        ("TENCENTUSDT", "12-15", "结了 0.1600，但查不到正股的分红", "没查到来由"),
    }
    paid = conn.execute("select symbol, actual_amount, actual_at from venue_action where actual_at is not null and ex_date = '2026-09-29'").fetchall()  # fmt: skip
    assert [(r["symbol"], r["actual_amount"]) for r in paid] == [("SAMSUNGUSDT", Decimal("3.2143"))]
    status = conn.execute("select ex_date, status from corp_action where figi = 'EWY' order by 1").fetchall()  # fmt: skip
    assert [r["status"] for r in status] == ["unverified", "verified", "unverified", "unverified"]


def test_settlements_are_compared_with_the_final_amount(conn):
    """三星 9 月那次：先按预估的 4,500 结，后来定了 4,601。"""
    event = {
        "ticker": "005930 KS", "kind": "cash_dividend", "ex_date": "2026-09-29", "currency": "KRW",
        "versions": [
            {"amount": "4500", "estimated": True, "known": "2026-09-28T12:45:07+00:00", "source": "a"},
            {"amount": "4601", "known": "2026-11-05T07:00:06+00:00", "source": "b"},
        ],
    }  # fmt: skip
    inputs = make(events=[event], special=[("SAMSUNGUSDT", "09-28T23:00", "3.2143")])
    actions.fill(conn, inputs, NOW)
    assert [f.what for f in actions.settle(conn, inputs)[1]] == ["结了，但金额差 -2.2%"]


# ---- 导出 ----


def test_export_speaks_the_contracts_units(conn):
    split = {
        "ticker": "EWY US", "kind": "split", "ex_date": "2026-11-20",
        "versions": [{"shares": [8, 1], "known": "2026-11-11T02:30:26+00:00", "source": "x"}],
        "contracts": {"EWYUSDT": {"effective": "2026-11-20T01:00:00+00:00", "resume": "2026-11-20T02:45:00+00:00"}},
    }  # fmt: skip
    dividends = [("700 HK", "09-03", "3.9"), ("005930 KS", "09-29", "4500")]
    assert actions.fill(conn, make(dividends, splits=[("EWY US", "11-20", 8, 1)], events=[split]), NOW) == []  # fmt: skip
    got = {a["symbol"]: a for a in actions.export(conn)}
    ns = lambda text: int(at(text).timestamp()) * 10**9  # noqa: E731
    assert got["EWYUSDT"] == {
        "venue": "binance_um", "symbol": "EWYUSDT", "kind": "split", "ex_date": "2026-11-20", "treatment": "contract_adjust",
        "reduce_only_ns": None, "effective_ns": ns("11-20T01:00"), "resume_ns": ns("11-20T02:45"),
        "versions": [{"known_ns": ns("11-11T02:30") + 26 * 10**9, "estimated": False, "shares_new": 8, "shares_old": 1}],
    }  # fmt: skip
    assert (got["xyz:EWY"]["treatment"], got["xyz:EWY"]["effective_ns"]) == ("settle_close", ns("11-19T21:00"))  # fmt: skip
    amount = {s: a["versions"][0].get("amount") for s, a in got.items()}
    assert amount["TENCENTUSDT"] == "0.50000000"
    assert amount["HK0700USDT"] == "3.90000000"  # 价格就是港币数的合约，不折算
    assert amount["SAMSUNGUSDT"] == "3.21428571"
    json.dumps(list(got.values()))


@pytest.mark.parametrize(
    "bad",
    [
        {"kind": "split", "shares_new": 8},  # 少一个
        {"kind": "split", "shares_new": 1, "shares_old": 1},  # 没变
        {"kind": "split", "shares_new": 8, "shares_old": 1, "amount": 1, "currency": "USD"},
        {"kind": "cash_dividend", "amount": 1},  # 没写货币
        {"kind": "cash_dividend", "amount": -1, "currency": "USD"},
        {"kind": "rename"},
    ],
)
def test_the_table_refuses_half_written_events(conn, bad):
    row = {"figi": "X", "ex_date": NOW, "version": 1, "estimated": False, "known_at": NOW, "status": "verified", "source": "x", **bad}  # fmt: skip
    with pytest.raises(psycopg.errors.IntegrityError):
        conn.execute(f"insert into corp_action ({', '.join(row)}) values ({', '.join(['%s'] * len(row))})", list(row.values()))  # fmt: skip


# ---- 命令行 ----


def test_main_exits_3_until_someone_explains(database_url, tmp_path, monkeypatch, capsys):
    monkeypatch.setenv("QUANT_DATABASE_URL", database_url)
    missed = [("EWY US", "06-15", "0.50")]
    monkeypatch.setattr(actions, "load", lambda root: make(missed))
    with pytest.raises(SystemExit) as stop:
        actions.main(["--root", str(tmp_path)])
    assert stop.value.code == 3
    assert "要人看的：1\n  2026-06-15 EWYUSDT：该结没结\n" in capsys.readouterr().out
    note = {"ticker": "EWY US", "kind": "cash_dividend", "ex_date": "2026-06-15", "contracts": {"EWYUSDT": {"note": "没查到为什么"}}}  # fmt: skip
    monkeypatch.setattr(actions, "load", lambda root: make(missed, events=[note]))
    actions.main(["--root", str(tmp_path)])
    assert "2026-06-15 EWYUSDT：该结没结。没查到为什么" in capsys.readouterr().out
    table = json.loads((tmp_path / "corp_actions.json").read_text())
    assert [a["symbol"] for a in table["actions"]] == ["EWYUSDT", "xyz:EWY"]
    assert table["through_ns"] == at("09-29T00:00").timestamp() * 1e9  # 汇率表的最后一天


def test_missing_raw_data_stops_before_touching_the_tables(tmp_path):
    (tmp_path / "corp").mkdir()
    table = identity.load()
    raw = {
        "yahoo": {"stocks": {s.ticker: {} for s in table.values()}, "fx": {}},
        "binance": {s: {} for v, s in table if v == "binance_um"},
        "hyperliquid": {s: 0 for v, s in table if v == "hyperliquid_xyz"},
    }

    def save():
        for name, content in raw.items():
            (tmp_path / "corp" / f"{name}.json").write_text(json.dumps(content))

    save()
    assert len(actions.load(tmp_path).stocks) == len(table)
    del raw["binance"]["SPYUSDT"], raw["hyperliquid"]["xyz:SNDK"], raw["yahoo"]["stocks"]["EWZ US"]
    save()
    with pytest.raises(SystemExit, match="EWZ US、SPYUSDT、xyz:SNDK"):
        actions.load(tmp_path)


# ---- 仓库里那两份配置 ----


def test_the_rules_file_covers_every_market_and_names_real_contracts():
    table = identity.load()
    assert {s.market for s in table.values()} <= RULES["markets"].keys()
    for market, place in RULES["markets"].items():
        actions.moment(place["ex_from"], market, place["zone"], date(2026, 11, 20))
    for rule in RULES["rules"]:
        assert rule["source"].startswith("https://")
        assert {(rule["venue"], s) for s in rule.get("symbols", [])} <= table.keys()
        assert ("reduce_only_min" in rule) == ("resume_min" in rule)


def test_the_hand_written_file_is_sound():
    table = identity.load()
    inputs = make(events=MANUAL["events"])._replace(stocks=table)
    figi = {s.ticker: s.figi for s in table.values()}
    contracts = {}
    for (_, symbol), stock in table.items():
        contracts.setdefault(stock.figi, set()).add(symbol)
    for key, event in actions.from_manual(inputs).items():
        assert key.figi == figi[event["ticker"]]
        assert event.get("contracts", {}).keys() <= contracts[key.figi], event["ticker"]
        found: list[Version] = event["versions"]
        assert found or any("note" in c for c in event["contracts"].values()), event["ticker"]
        assert [v.known_at for v in found if v.known_at] == sorted(v.known_at for v in found if v.known_at)  # fmt: skip
        for v in found:
            assert v.source.startswith("https://")
            assert v.known_at is None or v.known_at.utcoffset().total_seconds() == 0
            assert key.kind == "split" or event["currency"]
    for stray in MANUAL["strays"]:
        assert ("binance_um", stray["symbol"]) in table and stray["note"]
        date.fromisoformat(stray["day"])
