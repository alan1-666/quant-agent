"""名单里的币：按成员月份下载和转换。网络全是假的。"""

import hashlib
import io
import json
import re
import threading
import zipfile
from datetime import UTC, datetime
from pathlib import Path

import httpx
import numpy as np
import pytest

from research.data import binance as bn
from research.data import members as mb
from research.data.colfile import read_dataset
from research.stocks import identity

REPO = Path(__file__).parents[2]
CUT = int(datetime(2022, 5, 12, 15, 30, tzinfo=UTC).timestamp() * 1000)
HOURS = 8 * bn.HOUR_MS


class Binance:
    """假的数据站加 REST。价格是「月份号.分钟序号」，成交额每分钟 100 美元，下架后是没有成交的平线。"""

    def __init__(self, cut=None):
        self.cut, self.calls, self.hole, self.limited, self.flaky = cut or {}, [], None, None, 0
        self.born = 0  # 上线时刻。之前没有行情，但是有资金费的结算记录，真的币安就是这样
        self.missing, self.no_marks_before, self.skip_funding = set(), 0, None
        self.broken = lambda url: None  # 返回一个响应或者抛异常，就代替正常的回答

    def client(self):
        return httpx.Client(transport=httpx.MockTransport(self))

    def __call__(self, request):
        url, q = str(request.url), request.url.params
        self.calls.append((request.method, url))
        if self.limited:
            return httpx.Response(self.limited, headers={"Retry-After": "120"})
        if self.flaky:
            self.flaky -= 1
            return httpx.Response(503)
        if (bad := self.broken(url)) is not None:
            return bad
        if url.endswith("exchangeInfo"):
            info = json.loads((REPO / "tests/data/exchange_info.json").read_text())
            return httpx.Response(200, json=info)
        if "fapi" in url:
            lo, hi, n = int(q["startTime"]), int(q["endTime"]), int(q["limit"])
            step = HOURS if "fundingRate" in url else bn.HOUR_MS
            ts = [t for t in range(lo // step * step, hi + 1, step) if t >= lo][:n]
            if "fundingRate" in url:
                return httpx.Response(200, json=[
                    {"fundingTime": t + 3, "fundingRate": "0.0001", "markPrice": "" if t < self.no_marks_before else "5.5"}
                    for t in ts])  # fmt: skip
            return httpx.Response(200, json=[[t, "7.25"] for t in ts])
        name = url.rsplit("/", 1)[1].removesuffix(".CHECKSUM")
        if name in self.missing:
            return httpx.Response(404)
        body = self.archive(name)
        if url.endswith("CHECKSUM"):
            return httpx.Response(200, text=f"{hashlib.sha256(body).hexdigest()}  {name}\n")
        if request.method == "HEAD":
            return httpx.Response(200, headers={"Content-Length": str(len(body))})
        return httpx.Response(200, content=body)

    def archive(self, name):
        symbol, month = name.split("-")[0], name[-11:-4]
        start, end = bn._month_ms(month), bn.month_end_ms(month)
        cut = self.cut.get(symbol, end)
        if "fundingRate" in name:
            rows = [f"{t + 1},8,0.00010000" for t in range(start, end, HOURS) if t != self.skip_funding]  # fmt: skip
        else:
            m = int(month[-2:])
            rows = [
                f"{t},{m}.5,{m}.9,{m}.1,{m}.5,{int(t < cut)},0,{100 if t < cut else 0},1,0,0,0"
                for t in range(max(start, self.born), end, bn.MINUTE_MS) if t != self.hole
            ]  # fmt: skip
        out = io.BytesIO()
        with zipfile.ZipFile(out, "w", zipfile.ZIP_STORED) as z:
            z.writestr(zipfile.ZipInfo("x.csv"), "\n".join(rows))
        return out.getvalue()


@pytest.fixture(autouse=True)
def no_waiting(monkeypatch):
    monkeypatch.setattr(bn.time, "sleep", lambda s: None)


# ---- 分段、滑点、编号


def test_member_months_become_unbroken_spans():
    assert mb.segments(["2021-11", "2021-12", "2022-01", "2022-04"]) == [
        ("2021-11", "2022-01"),
        ("2022-04", "2022-04"),
    ]


def test_the_last_month_on_the_list_stays_open_until_the_next_selection():
    ns = lambda month: bn._month_ms(month) * 1_000_000  # noqa: E731
    spans = [("2026-01", "2026-03"), ("2026-06", "2026-11")]
    never = mb.NEVER_MS
    assert mb.member_ns(spans, "2026-11", never) == [[ns("2026-01"), ns("2026-04")], [ns("2026-06"), None]]  # fmt: skip
    # 名单往后写了一个月，它没再入选，就到月底为止
    assert mb.member_ns(spans, "2026-12", never)[-1] == [ns("2026-06"), ns("2026-12")]
    # 已经定了下架时刻的，到那一刻为止，哪怕它还在最新的名单里
    cut = bn._month_ms("2026-11") + 3_600_000
    assert mb.member_ns(spans, "2026-11", cut)[-1] == [ns("2026-06"), cut * 1_000_000]


def test_quieter_coins_pay_more_slippage():
    got = [mb.slippage_for(x) for x in (5e9, 1e9, 9e8, 3e7, 2.9e7, 5e6, 4e6, 0)]
    assert got == ["0.0002", "0.0002", "0.0005", "0.0005", "0.001", "0.001", "0.002", "0.002"]


def test_every_member_has_an_id_and_ids_give_nothing_away():
    ids = json.loads((REPO / "config/instruments.json").read_text())
    members = json.loads((REPO / "config/universe.json").read_text())["members"]
    um = ids["binance_um"]
    stocks = [s for s in um if ("binance_um", s) in identity.load()]
    assert um.keys() == members.keys() | set(stocks) and len(stocks) == 12
    every = [i for venue, v in ids.items() if venue != "comment" for i in v.values()]
    assert sorted(every) == list(range(1, len(every) + 1))  # 不重复，也没有空当
    # 编号按第一次入选的先后来，锁箱期才入选的排在最后：看得见的编号里没有缺口
    alts = sorted((s for s in members if s not in bn.COMPLETE), key=um.get)
    assert [members[s][0] for s in alts] == sorted(members[s][0] for s in alts)
    # 股票合约接在后面。它们整个不给 agent 看，所以不会露出前面的空当
    assert min(um[s] for s in stocks) > max(um[s] for s in members)


def test_every_member_gets_refdata_including_the_vanished_ones():
    info = json.loads((REPO / "tests/data/exchange_info.json").read_text())
    ids = json.loads((REPO / "config/instruments.json").read_text())["binance_um"]
    ids = {s: i for s, i in ids.items() if ("binance_um", s) not in identity.load()}
    gone = json.loads((REPO / "research/data/delisted.json").read_text())["symbols"]
    listed = {s["symbol"] for s in info["symbols"]}
    assert {s["symbol"] for s in gone} == ids.keys() - listed
    assert all("https://" in s["source"] for s in gone)  # 没有依据的不许填
    # 已下架但还在接口里的，精度照样有
    assert next(s for s in info["symbols"] if s["symbol"] == "OMGUSDT")["status"] == "SETTLING"
    info["symbols"] += gone
    doc = bn.refdata_from_exchange_info(info, ids, "0.0002", "0.0005", "0")["instruments"]
    assert len(doc) == len(ids)
    luna = next(e for e in doc if e["symbol"] == "LUNAUSDT")
    assert (luna["price_exp"], luna["qty_exp"], luna["min_notional"]) == (4, 0, "5")


# ---- 整条流程


def test_spans_are_joined_and_the_delisted_one_stops_on_time(tmp_path):
    net = Binance(cut={"LUNAUSDT": CUT})
    net.no_marks_before = bn._month_ms("2022-05")  # 三月没有标记价格，用指数价
    members = {"LUNAUSDT": ["2022-03", "2022-05"]}
    btc = {"id": 1, "venue": "binance_um", "symbol": "BTCUSDT"}
    bn.save_refdata(tmp_path, [btc])
    mb.run(net.client(), tmp_path, members, prune=True)

    bars = read_dataset(tmp_path / "col/binance_um/LUNAUSDT/bars")
    t = bars["open_time_ns"] // 1_000_000
    march = 31 * 1440
    assert t[0] == bn._month_ms("2022-03") and t[march - 1] == bn.month_end_ms("2022-03") - 60_000
    assert t[march] == bn._month_ms("2022-05") and t[-1] == CUT - 60_000  # 15:29 那根是最后一根
    assert len(t) == march + (CUT - bn._month_ms("2022-05")) // 60_000
    assert bars["close"][[0, -1]].tolist() == [35_000, 55_000]
    funding = read_dataset(tmp_path / "col/binance_um/LUNAUSDT/funding")
    assert len(funding["rate"]) == 31 * 3 + 11 * 3 + 2  # 5 月 12 日 0 点、8 点；16 点已经下架
    assert funding["price"][[0, -1]].tolist() == [72_500, 55_000]

    doc = json.loads((tmp_path / "refdata.json").read_text())["instruments"]
    assert doc[0] == btc and doc[1]["id"] == 29 and doc[1]["slippage"] == "0.002"
    ns = lambda ms: ms * 1_000_000  # noqa: E731
    assert doc[1]["members"] == [
        [ns(bn._month_ms("2022-03")), ns(bn._month_ms("2022-04"))],
        [ns(bn._month_ms("2022-05")), ns(CUT)],
    ]
    assert not list((tmp_path / "raw/binance_um/klines_1m").rglob("*.zip"))

    # 原始文件清掉了，重跑也不再下载，只问一次 exchangeInfo
    net.calls.clear()
    mb.run(net.client(), tmp_path, members, prune=False)
    assert [u.rsplit("/", 1)[1] for _, u in net.calls] == ["exchangeInfo"]


def test_a_broken_coin_is_left_out_and_the_rest_go_on(tmp_path):
    net = Binance()
    net.hole = bn._month_ms("2021-01") + 60_000  # 每个币这个月都缺一分钟
    bn.save_refdata(tmp_path, [{"id": 15, "venue": "binance_um", "symbol": "BANDUSDT"}])
    members = {"BANDUSDT": ["2021-01"], "OMGUSDT": ["2021-02"], "NEWUSDT": ["2021-02"]}
    with pytest.raises(SystemExit) as e:
        mb.run(net.client(), tmp_path, members, prune=False)
    why = str(e.value)
    assert "1 个完成，2 个排除" in why and "缺了 1 分钟" in why and "没有给 NEWUSDT 分配编号" in why
    doc = json.loads((tmp_path / "refdata.json").read_text())["instruments"]
    assert [i["symbol"] for i in doc] == ["OMGUSDT"]  # 旧的那条也撤掉，回测会明确报错
    assert not (tmp_path / "col/binance_um/BANDUSDT").exists()


def test_a_settlement_missing_from_the_file_is_an_error(tmp_path):
    net = Binance()
    net.skip_funding = bn._month_ms("2021-02") + HOURS
    with pytest.raises(SystemExit, match="文件里 83 次，接口给了 84 次"):
        mb.run(net.client(), tmp_path, {"OMGUSDT": ["2021-02"]}, prune=False)


@pytest.mark.parametrize("minute", [bn._month_ms("2021-02"), bn.month_end_ms("2021-02") - 60_000])
def test_a_span_has_to_reach_both_ends_of_the_month(tmp_path, minute):
    net = Binance()
    net.hole = minute  # 少的是头一根或最后一根，中间没有洞
    with pytest.raises(SystemExit, match="K 线：应该从"):
        mb.run(net.client(), tmp_path, {"OMGUSDT": ["2021-02"]}, prune=False)


def test_new_months_get_their_own_settle_prices(tmp_path):
    net = Binance()
    mb.run(net.client(), tmp_path, {"OMGUSDT": ["2021-02"]}, prune=False)
    mb.run(net.client(), tmp_path, {"OMGUSDT": ["2021-02", "2021-03"]}, prune=False)
    funding = read_dataset(tmp_path / "col/binance_um/OMGUSDT/funding")
    assert len(funding["price"]) == (28 + 31) * 3


def test_settle_prices_without_the_dividend_mark_are_fetched_again(tmp_path):
    net, members = Binance(), {"OMGUSDT": ["2021-02"]}
    mb.run(net.client(), tmp_path, members, prune=False)
    path = tmp_path / "lake/binance_um/funding_mark/OMGUSDT.parquet"
    bn.pl.read_parquet(path).drop("special").write_parquet(path)  # 12-26 以前取的就是这样
    mb.run(net.client(), tmp_path, members, prune=False)
    assert "special" in bn.pl.read_parquet(path).columns


@pytest.mark.parametrize("lost", ["index_1h", "funding_mark"])
def test_an_interrupted_settle_heals_itself(tmp_path, monkeypatch, lost):
    """给老数据补一个月，两份结算价的任何一份没写完，重跑都会补上。"""
    net, write = Binance(), bn.pl.DataFrame.write_parquet
    net.no_marks_before = bn._month_ms("2022-01")  # 没有标记价格，两份都要用到
    mb.run(net.client(), tmp_path, {"OMGUSDT": ["2021-02"]}, prune=False)

    def dies(df, path, *a, **kw):
        write(df, path, *a, **kw)
        if lost in str(path):
            path.write_bytes(path.read_bytes()[:50])  # 写了一半
            raise KeyboardInterrupt

    members = {"OMGUSDT": ["2021-02", "2021-03"]}
    monkeypatch.setattr(bn.pl.DataFrame, "write_parquet", dies)
    with pytest.raises(KeyboardInterrupt):
        mb.run(net.client(), tmp_path, members, prune=False)
    monkeypatch.setattr(bn.pl.DataFrame, "write_parquet", write)
    mb.run(net.client(), tmp_path, members, prune=False)
    assert len(read_dataset(tmp_path / "col/binance_um/OMGUSDT/funding")["price"]) == (28 + 31) * 3
    # 已经转完又被删掉一份的，也一样
    (tmp_path / f"lake/binance_um/{lost}/OMGUSDT.parquet").unlink()
    mb.run(net.client(), tmp_path, members, prune=False)


# ---- 下架


def test_a_coin_delisted_inside_its_membership_is_cut_there(tmp_path):
    """MATIC 2024-09-04 09:00 UTC 下架换成 POL，名单里它的最后一个月是 2024-09。"""
    cut = int(datetime(2024, 9, 4, 9, tzinfo=UTC).timestamp() * 1000)
    net = Binance(cut={"MATICUSDT": cut})
    mb.run(net.client(), tmp_path, {"MATICUSDT": ["2024-08", "2024-09"]}, prune=False)
    bars = read_dataset(tmp_path / "col/binance_um/MATICUSDT/bars")
    assert bars["open_time_ns"][-1] // 1_000_000 == cut - 60_000 and (bars["volume"] > 0).all()
    funding = read_dataset(tmp_path / "col/binance_um/MATICUSDT/funding")
    assert len(funding["rate"]) == 31 * 3 + 3 * 3 + 2  # 最后一次是 4 日 8 点


def test_an_unknown_delisting_is_an_error_not_a_flat_line(tmp_path):
    net = Binance(cut={"OMGUSDT": bn._month_ms("2021-02") + 12 * bn.HOUR_MS})
    with pytest.raises(SystemExit, match=f"结尾连续 {27 * 1440 + 720} 分钟没有成交"):
        mb.run(net.client(), tmp_path, {"OMGUSDT": ["2021-02"]}, prune=False)
    assert not (tmp_path / "col/binance_um/OMGUSDT").exists()


def test_a_short_halt_is_fine_but_a_silent_day_is_not():
    v = np.ones(5000)
    v[1000:1099] = 0  # BTC 停机最长的一次，99 分钟
    v[-119:] = 0
    bn.check_traded(v, "x")
    with pytest.raises(bn.DataError, match="结尾连续 120 分钟"):
        bn.check_traded(np.r_[v, 0.0], "x")
    v[2000:3440] = 0
    with pytest.raises(bn.DataError, match="中间连续 1440 分钟"):
        bn.check_traded(v, "x")
    with pytest.raises(bn.DataError, match="结尾连续 300 分钟"):
        bn.check_traded(np.zeros(300), "x")


def test_a_span_after_the_delisting_means_the_list_is_wrong(tmp_path):
    net = Binance(cut={"LUNAUSDT": CUT})
    with pytest.raises(SystemExit, match="整个在下架之后"):
        mb.run(net.client(), tmp_path, {"LUNAUSDT": ["2022-05", "2022-07"]}, prune=False)


def test_a_coin_without_a_trading_rule_is_left_out(tmp_path, monkeypatch):
    ids = {"binance_um": {"GONEUSDT": 6}}
    for name, doc in (("instruments", ids), ("research", {"lockbox_start": "2026-06-01"}),
                      ("universe", {"rule": {"last": "2026-11"}})):  # fmt: skip
        (tmp_path / "config").mkdir(exist_ok=True)
        (tmp_path / f"config/{name}.json").write_text(json.dumps(doc))
    monkeypatch.setattr(mb, "REPO", tmp_path)
    with pytest.raises(SystemExit, match="exchangeInfo 里没有 GONEUSDT"):
        mb.run(Binance().client(), tmp_path / "data", {"GONEUSDT": ["2021-02"]}, prune=False)


def test_slippage_ignores_what_happens_after_the_lockbox_opens(tmp_path):
    net = Binance()
    net.cut["OMGUSDT"] = bn._month_ms("2021-03")  # 三月没有成交
    jobs = mb.wanted(tmp_path, {"OMGUSDT": ["2021-02", "2021-03"]})
    mb.download(net.client(), tmp_path, jobs)
    ask = lambda lockbox: mb.quietest_month(tmp_path, "OMGUSDT", ["2021-02", "2021-03"], lockbox, None)  # noqa: E731 # fmt: skip
    assert ask("2021-03") == 144_000 and ask("2021-04") == 0
    assert ask("2021-02") == 0  # 锁箱期才入选的，只能用它自己的月份


def test_slippage_does_not_count_the_minutes_after_delisting(tmp_path):
    cut = bn._month_ms("2021-02") + 3 * 24 * bn.HOUR_MS
    net = Binance(cut={"OMGUSDT": cut})
    mb.download(net.client(), tmp_path, mb.wanted(tmp_path, {"OMGUSDT": ["2021-02"]}))
    got = mb.quietest_month(tmp_path, "OMGUSDT", ["2021-02"], "2026-06", cut)
    assert got == 144_000  # 不截的话摊到 28 天，只剩一成


# ---- 股票合约


def stock_market(monkeypatch):
    """只登记了 EWT 一只，2026-06-01 13:50 上线。"""
    net = Binance()
    net.born = int(datetime(2026, 6, 1, 13, 50, tzinfo=UTC).timestamp() * 1000)
    info = json.loads((REPO / "tests/data/exchange_info.json").read_text())
    info["symbols"].append(info["symbols"][0] | {
        "symbol": "EWTUSDT", "underlyingType": "EQUITY", "onboardDate": net.born, "pricePrecision": 5, "quantityPrecision": 2,
        "filters": [{"filterType": "PRICE_FILTER", "tickSize": "0.01"}, {"filterType": "LOT_SIZE", "stepSize": "0.01"},
                    {"filterType": "MIN_NOTIONAL", "notional": "5"}],
    })  # fmt: skip
    net.broken = lambda url: (
        httpx.Response(200, json=info) if url.endswith("exchangeInfo") else None
    )
    only = {k: v for k, v in identity.load().items() if k == ("binance_um", "EWTUSDT")}
    monkeypatch.setattr(identity, "load", lambda: only)
    real = httpx.Client
    monkeypatch.setattr(httpx, "Client", lambda **kw: real(transport=httpx.MockTransport(net)))
    return net, info


def test_a_stock_contract_starts_the_minute_it_was_listed(tmp_path, monkeypatch):
    net, _ = stock_market(monkeypatch)
    bn.main(["--root", str(tmp_path), "stocks", "--to", "2026-07"])
    bars = read_dataset(tmp_path / "col/binance_um/EWTUSDT/bars")["open_time_ns"] // 1_000_000
    assert (bars[0], bars[-1]) == (net.born, bn.month_end_ms("2026-07") - 60_000)
    funding = read_dataset(tmp_path / "col/binance_um/EWTUSDT/funding")["funding_time_ns"]
    assert funding[0] // 1_000_000 == bn._month_ms("2026-06") + 2 * HOURS  # 上线那天 16 点
    assert len(funding) == 61 * 3 - 2
    (entry,) = json.loads((tmp_path / "refdata.json").read_text())["instruments"]
    assert (entry["id"], entry["market"], entry["slippage"]) == (72, "EQUITY", "0.002")
    assert "members" not in entry  # 写了的话，交易进程会当它是会进出名单的币


def test_a_stock_contract_whose_first_minutes_are_missing_is_left_out(tmp_path, monkeypatch):
    net, info = stock_market(monkeypatch)
    info["symbols"][-1]["onboardDate"] -= 60_000  # 交易所说早一分钟就上线了
    with pytest.raises(SystemExit, match="EWTUSDT.*K 线：应该从"):
        bn.main(["--root", str(tmp_path), "stocks", "--to", "2026-06"])
    del info["symbols"][-1]
    with pytest.raises(SystemExit, match="exchangeInfo 里没有 EWTUSDT"):
        bn.main(["--root", str(tmp_path), "stocks", "--to", "2026-06"])


# ---- 只看不下、限频、重试


def test_dry_run_only_asks_for_sizes_and_remembers_them(tmp_path, capsys):
    net = Binance()
    net.missing.add("OMGUSDT-fundingRate-2021-02.zip")
    members = {"OMGUSDT": ["2021-02", "2021-03"]}
    mb.list_files(net.client(), tmp_path, members)
    out = capsys.readouterr().out
    size = sum(len(net.archive(f"OMGUSDT-{k}")) for k in ("1m-2021-02.zip", "1m-2021-03.zip", "fundingRate-2021-03.zip"))  # fmt: skip
    assert "要下 4 个文件" in out and f"{size / 1e9:.2f} GB" in out
    assert "数据站上没有的 1 个：OMGUSDT-fundingRate-2021-02.zip" in out
    assert {m for m, _ in net.calls} == {"HEAD"} and len(net.calls) == 4
    mb.list_files(net.client(), tmp_path, members)
    assert len(net.calls) == 5  # 第二次只再问那个 404 的
    assert not list(tmp_path.rglob("*.zip"))


@pytest.mark.parametrize(("code", "why"), [(429, "太频繁"), (418, "被封了")])
def test_rate_limits_stop_everything_at_once(tmp_path, code, why):
    net = Binance()
    net.limited = code
    with pytest.raises(bn.RateLimited, match=f"{why}.*120 秒后再来"):
        mb.run(net.client(), tmp_path, {"OMGUSDT": ["2021-02"], "BANDUSDT": ["2021-02"]}, False)
    assert len(net.calls) == 1


def timeout(url):
    raise httpx.ReadTimeout("一直没回")


@pytest.mark.parametrize(
    ("where", "answer", "why"),
    [
        ("fundingRate?", lambda u: httpx.Response(400, request=httpx.Request("GET", u)), "HTTPStatusError.*400"),
        (".CHECKSUM", lambda u: httpx.Response(404, request=httpx.Request("GET", u)), "HTTPStatusError.*404"),
        (".zip", timeout, "ReadTimeout.*一直没回"),
        ("klines/BANDUSDT", None, "没有数据|Error"),  # 校验值对，内容读不懂
    ],
)  # fmt: skip
def test_a_network_error_leaves_out_one_coin_only(tmp_path, where, answer, why):
    net = Binance()
    if answer is None:
        good = net.archive
        junk = io.BytesIO()
        with zipfile.ZipFile(junk, "w") as z:
            z.writestr("x.csv", "1,<html>\n")
        net.archive = lambda name: junk.getvalue() if name.startswith("BANDUSDT-1m") else good(name)
    else:
        net.broken = lambda url: answer(url) if where in url and "BANDUSDT" in url else None
    members = {"BANDUSDT": ["2021-02"], "OMGUSDT": ["2021-02"]}
    with pytest.raises(SystemExit) as e:
        mb.run(net.client(), tmp_path, members, prune=False)
    assert "1 个完成，1 个排除" in str(e.value) and re.search(f"BANDUSDT：.*({why})", str(e.value))
    assert (tmp_path / "col/binance_um/OMGUSDT/bars/meta.json").exists()


def test_a_rate_limit_wins_over_other_errors(tmp_path):
    """同时下几个文件，前一个连不上、后一个被限频：要整个停下，不能只排除这个币再去问下一个。"""
    net = Binance()
    banned = threading.Event()

    def broken(url):
        if "1m-2021-02" in url:
            banned.wait(5)
            return httpx.Response(404)
        if "fundingRate-2021-02" in url:
            banned.set()
            return httpx.Response(418)

    net.broken = broken
    with pytest.raises(bn.RateLimited):
        mb.run(net.client(), tmp_path, {"BANDUSDT": ["2021-02"], "OMGUSDT": ["2021-02"]}, False)
    assert not any("OMGUSDT" in url for _, url in net.calls)


def test_server_errors_are_retried_a_few_times(tmp_path):
    net = Binance()
    net.flaky = 2
    path = bn.download(net.client(), tmp_path, "funding", "OMGUSDT", "2021-02")
    assert path.exists() and len(net.calls) == 4
    net.flaky = 99
    with pytest.raises(httpx.HTTPStatusError):
        bn.download(net.client(), tmp_path, "funding", "OMGUSDT", "2021-03")
    assert len(net.calls) == 9


def test_rest_leaves_room_for_others_on_the_same_address(monkeypatch):
    naps, used = [], "0"
    monkeypatch.setattr(bn.time, "sleep", naps.append)
    monkeypatch.setattr(bn, "_last_rest", bn.time.monotonic())
    serve = lambda r: httpx.Response(200, json=[], headers={"X-MBX-USED-WEIGHT-1M": used})  # noqa: E731
    client = httpx.Client(transport=httpx.MockTransport(serve))
    bn.rest(client, "https://x/y", {})
    assert len(naps) == 1 and naps[0] == pytest.approx(bn.REST_GAP_S, abs=0.05)
    used = "1300"
    bn.rest(client, "https://x/y", {})
    assert len(naps) == 3 and 0 < naps[2] <= 60  # 歇到下一分钟


def test_columns_are_what_the_backtest_expects(tmp_path, monkeypatch, capsys):
    monkeypatch.setattr(mb, "TICK_LIMIT", 1e-5)  # 最低价 2.1，一个 tick 是 0.0001
    mb.run(Binance().client(), tmp_path, {"OMGUSDT": ["2021-02"]}, prune=False)
    bars = read_dataset(tmp_path / "col/binance_um/OMGUSDT/bars")
    assert list(bars) == ["open_time_ns", "open", "high", "low", "close", "volume"]
    assert (np.diff(bars["open_time_ns"]) == 60_000_000_000).all()
    assert "一个 tick 占 0.0%" in capsys.readouterr().out
