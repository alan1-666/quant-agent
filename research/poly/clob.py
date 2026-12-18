"""批量取订单簿，只留前几档。"""

from concurrent.futures import ThreadPoolExecutor
from decimal import Decimal

import httpx

from .http import request_json

CLOB = "https://clob.polymarket.com"
BATCH = 500  # 接口一次最多 500 个代币
LEVELS = 10
WORKERS = 8  # 实测 2.2 万个代币：顺序约 100 秒，8 路并发约 9 秒；限频是每 10 秒 500 次

Levels = list[list[str]]


def top_levels(book: dict, n: int = LEVELS) -> tuple[Levels, Levels]:
    """返回 (买盘, 卖盘)，都是最优价在前。接口给的顺序不保证，所以自己排。"""

    def side(levels: list[dict], best_high: bool) -> Levels:
        ordered = sorted(levels, key=lambda x: Decimal(x["price"]), reverse=best_high)
        return [[x["price"], x["size"]] for x in ordered[:n]]

    return side(book.get("bids") or [], True), side(book.get("asks") or [], False)


def fetch_books(client: httpx.Client, token_ids: list[str]) -> dict[str, tuple[Levels, Levels]]:
    """代币编号 → (买盘, 卖盘)。接口没返回的代币不在结果里。任何一批失败，整轮失败。"""

    def batch(start: int) -> list[dict]:
        body = [{"token_id": t} for t in token_ids[start : start + BATCH]]
        return request_json(client, "POST", f"{CLOB}/books", json=body)

    with ThreadPoolExecutor(WORKERS) as pool:
        pages = list(pool.map(batch, range(0, len(token_ids), BATCH)))
    return {book["asset_id"]: top_levels(book) for page in pages for book in page}
