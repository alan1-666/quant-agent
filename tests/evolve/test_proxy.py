import json
import logging
import socket
import threading
import time
from decimal import Decimal

import httpx
import psycopg
import pytest

from research.evolve import proxy as px
from research.evolve.proxy import Meter, NotNow, Price, Proxy
from research.registry import store
from tests.evolve.conftest import KEY, ok

BODY = {"model": "m", "max_tokens": 500, "messages": [{"role": "user", "content": "你好"}]}
SIZE = len(json.dumps(BODY, ensure_ascii=False).encode())
PRICES = {"m": Price(Decimal("0.15"), Decimal("0.60"))}


@pytest.fixture(autouse=True)
def fast(monkeypatch):
    for name, value in {"POLL_S": 0.1, "BACKOFF_S": 0.05, "TIMEOUT_S": 0.4}.items():
        monkeypatch.setattr(px, name, value)


@pytest.fixture
def meter(db, model):
    m = Meter(db, model.url, KEY, PRICES, "openevolve")
    yield m
    m.close(5)


def rows(db, table="llm_usage") -> list[dict]:
    with store.connect(db) as c:
        return c.execute(f"select * from {table} order by created").fetchall()


def sql(db, text) -> None:
    with store.connect(db) as c:
        c.execute(text)


def at_most() -> Decimal:
    """说不清用了多少时该记的上限：输入按字节数，输出按 max_tokens，向上取到百万分之一美元。"""
    return ((SIZE * Decimal("0.15") + 500 * Decimal("0.60")) / 1_000_000).quantize(Decimal("0.000001"), "ROUND_UP")  # fmt: skip


def in_background(meter, **kwargs):
    out = {}

    def work():
        try:
            out["reply"] = meter.call(BODY, "r", **kwargs)
        except Exception as e:
            out["error"] = e

    t = threading.Thread(target=work)
    t.start()
    return t, out


def until(what) -> None:
    end = time.monotonic() + 5
    while not what():
        assert time.monotonic() < end
        time.sleep(0.01)


# ---- 记账


def test_usage_is_booked_at_the_configured_price(db, model, meter):
    model.answer = lambda n, req: ok("hi", 1234, 56)
    reply = meter.call(BODY, "r")
    assert reply.status == 200 and json.loads(reply.body)["choices"][0]["message"]["content"] == "hi"  # fmt: skip
    (row,) = rows(db)
    # 手算：1234 × 0.15 + 56 × 0.60 = 218.7 微美元，往上取整
    assert (row["prompt_tokens"], row["output_tokens"], row["cost_usd"]) == (1234, 56, Decimal("0.000219"))  # fmt: skip
    assert model.keys == [f"Bearer {KEY}"] and model.requests == [BODY]
    assert rows(db, "evolve_llm_call") == []


def test_thinking_tokens_that_only_show_in_the_total_are_counted():
    body = json.dumps({"usage": {"prompt_tokens": 10, "completion_tokens": 5, "total_tokens": 115}})
    assert px.tokens_used(body.encode()) == (10, 105)


@pytest.mark.parametrize("body", [b"<html>", b"[]", b"{}", b'{"usage": null}', b'{"usage": {"prompt_tokens": 1}}',
                                  b'{"usage": {"prompt_tokens": -1, "completion_tokens": 2}}',
                                  b'{"usage": {"prompt_tokens": 1.5, "completion_tokens": 2}}'])  # fmt: skip
def test_unusable_usage_is_not_guessed(body):
    assert px.tokens_used(body) is None


def test_a_reply_without_usage_is_an_error_and_booked_at_most(db, model, meter):
    model.answer = lambda n, req: (200, {}, {"choices": []})
    assert meter.call(BODY, "r").status == 502 and not meter.fatal
    assert [r["cost_usd"] for r in rows(db)] == [at_most()]
    for _ in range(px.MAX_REFUSALS - 1):
        meter.call(BODY, "r")
    # 每次都没有用量，就是这个接口用不了
    assert "没有用量" in meter.fatal
    assert meter.call(BODY, "r").status == 503 and len(model.requests) == px.MAX_REFUSALS


@pytest.mark.parametrize("choices", [[], None, [{}], [{"message": None}]])
def test_a_reply_without_an_answer_is_booked_but_refused(db, model, meter, choices):
    model.answer = lambda n, req: (200, {}, {"choices": choices, "usage": {"prompt_tokens": 7, "completion_tokens": 3}})  # fmt: skip
    reply = meter.call(BODY, "r")
    assert reply.status == 502 and "没有回答" in reply.body.decode()
    assert [(r["prompt_tokens"], r["output_tokens"]) for r in rows(db)] == [(7, 3)]


def test_a_call_lost_in_a_crash_is_booked_at_most_once(db, meter):
    meter._open(("openevolve", "r", "a"), "m", SIZE, 500)
    meter._open(("openevolve", "other", "b"), "m", SIZE, 500)
    assert meter.settle_leftovers("r") == 1 and meter.settle_leftovers("r") == 0
    assert [(r["run_id"], r["entry_id"], r["cost_usd"]) for r in rows(db)] == [("r", "a", at_most())]  # fmt: skip


# ---- 预算


def test_over_budget_nothing_is_sent_until_there_is_room(db, model, meter):
    sql(db, "update llm_budget set daily_usd = 0")
    t, out = in_background(meter)
    until(lambda: meter.state()[0] == "paused_budget")
    time.sleep(0.5)
    assert model.requests == [] and "上限 0" in meter.state()[1]
    sql(db, "update llm_budget set daily_usd = 1")
    t.join(5)
    assert out["reply"].status == 200 and len(model.requests) == 1 and meter.state()[0] == "running"


def test_a_caller_who_left_does_not_cost_anything(db, model, meter):
    sql(db, "update llm_budget set daily_usd = 0")
    left = threading.Event()
    t, out = in_background(meter, gone=left.is_set)
    until(lambda: meter.state()[0] == "paused_budget")
    left.set()
    t.join(5)
    assert isinstance(out["error"], NotNow)
    sql(db, "update llm_budget set daily_usd = 1")
    time.sleep(0.3)
    assert model.requests == [] and meter.state()[0] == "running"


def test_impatient_callers_are_told_right_away(db, model, meter):
    sql(db, "update llm_budget set daily_usd = 0")
    with pytest.raises(NotNow, match="今天已花"):
        meter.call(BODY, "r", patient=False)
    assert model.requests == []


def test_without_the_ledger_nothing_is_sent(model):
    down = Meter("postgresql://x:x@127.0.0.1:1/none", model.url, KEY, PRICES, "openevolve")
    with pytest.raises(NotNow, match="不记账就不发"):
        down.call(BODY, "r", patient=False)
    assert model.requests == []


def test_a_broken_ledger_stops_everything(db, model, meter):
    sql(db, "drop view llm_today")
    with pytest.raises(psycopg.errors.UndefinedTable):
        meter.call(BODY, "r")
    assert "llm_today" in meter.fatal and meter.call(BODY, "r").status == 503
    assert model.requests == []


# ---- 接口出错


@pytest.mark.parametrize("status", [429, 500, 503])
def test_throttling_and_outages_are_waited_out_for_free(db, model, meter, status):
    model.answer = lambda n, req: ok("好") if n > 3 else (status, {}, {"error": "忙"})
    assert meter.call(BODY, "r").status == 200
    assert len(model.requests) == 4 and len(rows(db)) == 1


def test_retry_after_is_respected(model, meter):
    model.answer = lambda n, req: ok("好") if n > 1 else (429, {"Retry-After": "1"}, {})
    started = time.monotonic()
    assert meter.call(BODY, "r").status == 200
    assert time.monotonic() - started >= 1


def test_an_unreachable_api_is_waited_out_for_free(db):
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    meter = Meter(db, f"http://127.0.0.1:{port}/v1", KEY, PRICES, "openevolve")
    t, out = in_background(meter)
    until(lambda: meter.state()[0] == "waiting_upstream")
    time.sleep(0.3)
    meter.close()
    t.join(5)
    assert isinstance(out["error"], NotNow) and rows(db) == [] and rows(db, "evolve_llm_call") == []


def test_timeouts_may_have_cost_money_so_they_are_booked_and_limited(db, model, meter):
    def slow(n, req):
        time.sleep(0.8)
        return ok("晚了")

    model.answer = slow
    assert meter.call(BODY, "r").status == 504
    assert len(model.requests) == px.MAX_TIMEOUTS
    assert [r["cost_usd"] for r in rows(db)] == [at_most()] * px.MAX_TIMEOUTS
    assert not meter.fatal  # 只放弃这一个请求


def test_a_refused_key_stops_after_a_few_and_never_shows_in_the_log(db, model, meter, caplog):
    # 第二种正好跨在截断的位置上，先截断再替换就漏了
    padded = ("x" * 275 + KEY).encode()
    model.answer = lambda n, req: (401, {}, padded if n % 2 else {"error": f"bad key {KEY}"})
    with caplog.at_level(logging.DEBUG):
        replies = [meter.call(BODY, "r") for _ in range(px.MAX_REFUSALS)]
    assert {r.status for r in replies} == {401} and "连续拒绝" in meter.fatal
    assert KEY[:8] not in caplog.text + meter.fatal + str(replies)
    assert rows(db) == []


def test_one_bad_request_does_not_count_against_the_next(model, meter):
    model.answer = lambda n, req: ok("好") if n % 2 else (400, {}, {"error": "太长"})
    for _ in range(px.MAX_REFUSALS * 2 + 2):
        meter.call(BODY, "r")
    assert not meter.fatal


@pytest.mark.parametrize("change, word", [
    ({"stream": True}, "流式"), ({"model": "别的"}, "单价"), ({"max_tokens": None}, "max_tokens"), ({"n": 3}, "n 只能是 1"),
])  # fmt: skip
def test_requests_whose_cost_cannot_be_bounded_are_refused(db, model, meter, change, word):
    reply = meter.call(BODY | change, "r")
    assert reply.status == 400 and word in reply.body.decode()
    assert model.requests == [] and rows(db) == []


def test_the_key_never_travels_in_the_clear(db):
    with pytest.raises(ValueError, match="https"):
        Meter(db, "http://api.example.com/v1", KEY, PRICES, "openevolve")


# ---- 转发


def test_the_proxy_serves_only_its_own_caller_on_loopback(db, model, meter):
    proxy = Proxy(meter, "r")
    host = proxy._server.server_address[0]
    mine = {"Authorization": f"Bearer {proxy.token}"}
    url = proxy.url + "/chat/completions"
    with httpx.Client(trust_env=False) as http:
        assert host == "127.0.0.1"
        assert http.post(url, json=BODY).status_code == 401
        assert http.post(proxy.url + "/embeddings", json=BODY, headers=mine).status_code == 404
        assert http.post(url, content=b"[1]", headers=mine).status_code == 400
        assert http.post(url, content=b"{", headers=mine).status_code == 400
        assert model.requests == []
        got = http.post(url, json=BODY, headers=mine)
        assert got.status_code == 200 and got.json()["usage"]["prompt_tokens"] == 1000
    assert [r["run_id"] for r in rows(db)] == ["r"]

    # 停在预算上时调用方断开，请求作废
    sql(db, "update llm_budget set daily_usd = 0")
    with httpx.Client(trust_env=False, timeout=0.5) as http, pytest.raises(httpx.ReadTimeout):
        http.post(url, json=BODY, headers=mine)
    until(lambda: meter.state()[0] == "running")
    proxy.close()
    assert len(model.requests) == 1


def test_closing_waits_for_the_reply_already_paid_for(db, model, meter):
    arrived = threading.Event()

    def slow(n, req):
        arrived.set()
        time.sleep(0.3)
        return ok("好", 7, 8)

    model.answer = slow
    proxy = Proxy(meter, "r")
    t, _ = in_background(meter)
    arrived.wait(5)
    proxy.close()
    t.join(5)
    assert [(r["prompt_tokens"], r["output_tokens"]) for r in rows(db)] == [(7, 8)]
