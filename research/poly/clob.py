"""用 REST 批量取完整订单簿。只给对账用，日常数据走推送（feed.py）。"""

from concurrent.futures import ThreadPoolExecutor

import httpx

from .http import request_json

CLOB = "https://clob.polymarket.com"
BATCH = 500  # 接口一次最多 500 个代币
WORKERS = 8


def fetch_books(client: httpx.Client, token_ids: list[str]) -> dict[str, dict]:
    """代币编号 → 接口返回的订单簿（含 hash、bids、asks）。任何一批失败就整个失败。"""

    def batch(start: int) -> list[dict]:
        body = [{"token_id": t} for t in token_ids[start : start + BATCH]]
        return request_json(client, "POST", f"{CLOB}/books", json=body)

    with ThreadPoolExecutor(WORKERS) as pool:
        pages = list(pool.map(batch, range(0, len(token_ids), BATCH)))
    return {book["asset_id"]: book for page in pages for book in page}
