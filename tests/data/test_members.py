"""名单里的币：按成员月份下载和转换。网络全是假的。"""

import hashlib
import io
import json
import zipfile
from datetime import UTC, datetime
from pathlib import Path

import httpx
import numpy as np
import pytest

from research.data import binance as bn
from research.data import members as mb
from research.data.colfile import read_dataset

REPO = Path(__file__).parents[2]
CUT = int(datetime(2022, 5, 12, 15, 30, tzinfo=UTC).timestamp() * 1000)
HOURS = 8 * bn.HOUR_MS


class Binance:
    """假的数据站加 REST。价格是「月份号.分钟序号」，成交额每分钟 100 美元，下架后是没有成交的平线。"""

    def __init__(self, cut=None):
        self.cut, self.calls, self.hole, self.limited, self.flaky = cut or {}, [], None, None, 0
        self.missing, self.no_marks_before, self.skip_funding = set(), 0, None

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
                f"{t},{m}.5,{m}.9,{m}.1,{m}.5,1,0,{100 if t < cut else 0},1,0,0,0"
                for t in range(start, end, bn.MINUTE_MS) if t != self.hole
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


def test_quieter_coins_pay_more_slippage():
    got = [mb.slippage_for(x) for x in (5e9, 1e9, 9e8, 3e7, 2.9e7, 5e6, 4e6, 0)]
    assert got == ["0.0002", "0.0002", "0.0005", "0.0005", "0.001", "0.001", "0.002", "0.002"]


def test_every_member_has_an_id_and_ids_give_nothing_away():
    ids = json.loads((REPO / "config/instruments.json").read_text())
    members = json.loads((REPO / "config/universe.json").read_text())["members"]
    um = ids["binance_um"]
    assert um.keys() == members.keys()
    every = [i for venue, v in ids.items() if venue != "comment" for i in v.values()]
    assert sorted(every) == list(range(1, len(every) + 1))  # 不重复，也没有空当
    # 编号按第一次入选的先后来，锁箱期才入选的排在最后：看得见的编号里没有缺口
    alts = sorted((s for s in um if s not in bn.COMPLETE), key=um.get)
    assert [members[s][0] for s in alts] == sorted(members[s][0] for s in alts)


def test_every_member_gets_refdata_including_the_vanished_ones():
    info = json.loads((REPO / "tests/data/exchange_info.json").read_text())
    ids = json.loads((REPO / "config/instruments.json").read_text())["binance_um"]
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


def test_a_coin_without_a_trading_rule_is_left_out(tmp_path, monkeypatch):
    ids = {"binance_um": {"GONEUSDT": 6}}
    for name, doc in (("instruments", ids), ("research", {"lockbox_start": "2026-06-01"})):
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
