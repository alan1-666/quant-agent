"""从 Gamma 接口拉未关闭的盘口，并整理成 poly_market 的一行。"""

import json
from collections.abc import Iterator
from decimal import Decimal

import httpx

from .http import request_json

GAMMA = "https://gamma-api.polymarket.com"


def iter_open_markets(client: httpx.Client, *, page_size: int = 100) -> Iterator[dict]:
    """按游标翻页，逐个给出未关闭的盘口。v1 和 v2 两种都要，否则默认只有 v1。"""
    cursor = None
    while True:
        params = [
            ("closed", "false"),
            ("limit", str(page_size)),
            ("version", "v1"),
            ("version", "v2"),
        ]
        if cursor:
            params.append(("after_cursor", cursor))
        page = request_json(client, "GET", f"{GAMMA}/markets/keyset", params=params)
        yield from page["markets"]
        cursor = page.get("next_cursor")
        if not cursor or not page["markets"]:
            return


def _json_list(value) -> list | None:
    """接口把列表编码成了字符串，比如 '["Yes", "No"]'。"""
    if isinstance(value, str) and value:
        value = json.loads(value)
    return value if isinstance(value, list) and value else None


def fee_rate(market: dict) -> Decimal | None:
    """吃单费 = 份数 × 费率 × p × (1 − p)。不收费返回 0；不是这个公式返回 None。"""
    if not market.get("feesEnabled"):
        return Decimal(0)
    schedule = market.get("feeSchedule") or {}
    if schedule.get("exponent") != 1 or schedule.get("takerOnly") is not True:
        return None
    return Decimal(str(schedule["rate"]))


def market_row(market: dict) -> dict:
    event = (market.get("events") or [{}])[0]
    return {
        "id": str(market["id"]),
        "condition_id": market.get("conditionId"),
        "event_id": str(event["id"]) if event.get("id") is not None else None,
        "event_title": event.get("title"),
        "question": market.get("question"),
        "description": market.get("description"),
        "resolution_source": market.get("resolutionSource"),
        "end_date": market.get("endDate"),
        "neg_risk": bool(market.get("negRisk")),
        "neg_risk_augmented": bool(event.get("negRiskAugmented")),
        "group_item_title": market.get("groupItemTitle"),
        "outcomes": _json_list(market.get("outcomes")),
        "tokens": _json_list(market.get("clobTokenIds")),
        "fee_rate": fee_rate(market),
        "volume_24h": Decimal(str(market.get("volume24hr") or 0)),
        "accepting_orders": bool(market.get("acceptingOrders")),
        "version": market.get("version"),
        "raw": market,
    }
