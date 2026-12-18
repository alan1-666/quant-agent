import json
from decimal import Decimal
from pathlib import Path

import httpx
import pytest

from research.poly import clob, gamma
from research.poly import http as poly_http
from research.poly.collect import changed_books

MARKET = json.loads((Path(__file__).parent / "fixtures" / "market.json").read_text())


def client_for(handler) -> httpx.Client:
    return httpx.Client(transport=httpx.MockTransport(handler))


def test_market_row_from_real_sample():
    row = gamma.market_row(MARKET)
    assert row["id"] == "559651"
    assert row["event_id"] == "30828"
    assert row["outcomes"] == ["Yes", "No"]
    assert len(row["tokens"]) == 2 and all(t.isdigit() for t in row["tokens"])
    assert row["fee_rate"] == Decimal("0.01")
    assert row["neg_risk"] is False and row["accepting_orders"] is True
    assert row["volume_24h"] > 0


def test_market_without_tokens_or_event_is_kept_but_not_pollable():
    row = gamma.market_row({"id": 1, "negRisk": True, "clobTokenIds": "", "events": []})
    assert row["tokens"] is None and row["event_id"] is None and row["neg_risk"] is True


@pytest.mark.parametrize(
    ("market", "expected"),
    [
        ({"feesEnabled": False, "feeSchedule": {"rate": 0.05}}, Decimal(0)),
        ({}, Decimal(0)),
        ({"feesEnabled": True, "feeSchedule": {"rate": 0.05, "exponent": 1, "takerOnly": True}}, Decimal("0.05")),
        ({"feesEnabled": True, "feeSchedule": {"rate": 0.05, "exponent": 2, "takerOnly": True}}, None),
        ({"feesEnabled": True, "feeSchedule": {"rate": 0.05, "exponent": 1, "takerOnly": False}}, None),
        ({"feesEnabled": True}, None),
    ],
)  # fmt: skip
def test_fee_rate(market, expected):
    assert gamma.fee_rate(market) == expected


def test_pagination_follows_cursor_and_asks_for_both_versions():
    seen = []

    def handler(request: httpx.Request) -> httpx.Response:
        seen.append(request.url.params)
        if "after_cursor" not in request.url.params:
            return httpx.Response(
                200, json={"markets": [{"id": 1}, {"id": 2}], "next_cursor": "c1"}
            )
        return httpx.Response(200, json={"markets": [{"id": 3}], "next_cursor": None})

    ids = [m["id"] for m in gamma.iter_open_markets(client_for(handler))]
    assert ids == [1, 2, 3]
    assert seen[0].get_list("version") == ["v1", "v2"] and seen[0]["closed"] == "false"
    assert seen[1]["after_cursor"] == "c1"


def test_top_levels_puts_best_price_first_whatever_the_input_order():
    book = {
        "bids": [{"price": "0.1", "size": "5"}, {"price": "0.3", "size": "7"}, {"price": "0.2", "size": "1"}],
        "asks": [{"price": "0.9", "size": "2"}, {"price": "0.4", "size": "3"}, {"price": "0.5", "size": "4"}],
    }  # fmt: skip
    bids, asks = clob.top_levels(book, n=2)
    assert bids == [["0.3", "7"], ["0.2", "1"]]
    assert asks == [["0.4", "3"], ["0.5", "4"]]
    assert clob.top_levels({}) == ([], [])


def test_fetch_books_batches_by_500():
    sizes = []

    def handler(request: httpx.Request) -> httpx.Response:
        body = json.loads(request.content)
        sizes.append(len(body))
        return httpx.Response(
            200, json=[{"asset_id": x["token_id"], "bids": [], "asks": []} for x in body]
        )

    books = clob.fetch_books(client_for(handler), [str(i) for i in range(1200)])
    assert sorted(sizes) == [200, 500, 500] and len(books) == 1200


def test_request_retries_on_503_then_succeeds(monkeypatch):
    monkeypatch.setattr(poly_http.time, "sleep", lambda s: None)
    calls = []

    def handler(request):
        calls.append(1)
        return httpx.Response(503) if len(calls) < 3 else httpx.Response(200, json={"ok": True})

    assert poly_http.request_json(client_for(handler), "GET", "https://x/") == {"ok": True}
    assert len(calls) == 3


def test_request_gives_up_and_does_not_retry_client_errors(monkeypatch):
    monkeypatch.setattr(poly_http.time, "sleep", lambda s: None)
    calls = []

    def handler(request):
        calls.append(1)
        return httpx.Response(400)

    with pytest.raises(httpx.HTTPStatusError):
        poly_http.request_json(client_for(handler), "GET", "https://x/")
    assert len(calls) == 1

    with pytest.raises(httpx.HTTPStatusError):
        poly_http.request_json(
            client_for(lambda r: httpx.Response(503)), "GET", "https://x/", attempts=2
        )


def test_changed_books_keeps_only_differences():
    last: dict = {}
    a = (["0.3", "1"], ["0.4", "1"])
    assert changed_books({"t1": a, "t2": a}, last) == {"t1": a, "t2": a}
    b = (["0.3", "2"], ["0.4", "1"])
    assert changed_books({"t1": a, "t2": b}, last) == {"t2": b}
    assert changed_books({"t1": a, "t2": b}, last) == {}
