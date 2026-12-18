"""带重试的 HTTP 请求。"""

import time

import httpx

RETRY_STATUS = {429, 500, 502, 503, 504}


def new_client() -> httpx.Client:
    return httpx.Client(timeout=30, headers={"User-Agent": "web3-quant-research"})


def request_json(client: httpx.Client, method: str, url: str, *, attempts: int = 4, **kw):
    """请求并解析 JSON。网络错误和限流、服务端错误会退避重试，其他状态码直接抛出。"""
    for i in range(attempts):
        try:
            r = client.request(method, url, **kw)
            if r.status_code not in RETRY_STATUS:
                r.raise_for_status()
                return r.json()
            err: Exception = httpx.HTTPStatusError(
                f"{r.status_code}", request=r.request, response=r
            )
        except httpx.TransportError as e:
            err = e
        if i == attempts - 1:
            raise err
        time.sleep(2**i)
