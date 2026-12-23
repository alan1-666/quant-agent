"""选币：每半年按当时的成交额决定哪些永续在名单里。

    python -m research.data.universe      # 重新算一遍，写 config/universe.json

规则只用当时已经知道的东西：每年 4 月 1 日和 10 月 1 日，按前三个完整月的成交额排名，
前 ENTER 名进名单，已经在名单里的掉出前 LEAVE 名才移出。已下市的币一样参加排名，
否则选进来的都是活到今天的赢家。
"""

import csv
import io
import json
import zipfile
from concurrent.futures import ThreadPoolExecutor
from datetime import UTC, datetime
from pathlib import Path
from xml.etree import ElementTree

import httpx

from research.data.binance import BASE, REST, _month_ms, months

ENTER, LEAVE = 15, 30
FIRST = "2020-04"  # 币安永续从 2020-01 起才有够多的币
OUT = Path("config/universe.json")
LISTING = "https://s3-ap-northeast-1.amazonaws.com/data.binance.vision"
# 指数、稳定币和黄金。还在 exchangeInfo 里的股票类永续按 underlyingType 排除，不用列在这里
NOT_COINS = {"USDCUSDT", "BTCDOMUSDT", "DEFIUSDT", "FOOTBALLUSDT", "BLUEBIRDUSDT", "PAXGUSDT", "XAUTUSDT"}  # fmt: skip


def shift(month: str, by: int) -> str:
    y, m = divmod(int(month[:4]) * 12 + int(month[5:]) - 1 + by, 12)
    return f"{y:04d}-{m + 1:02d}"


def select(volume: dict[str, dict[str, float]], last: str, enter: int = ENTER, leave: int = LEAVE) -> dict[str, list[str]]:  # fmt: skip
    """volume：品种 → 月份 → 成交额，没有交易的月份不出现。返回 品种 → 在名单里的月份。"""
    members: dict[str, list[str]] = {}
    current: set[str] = set()
    at = FIRST
    while at <= last:
        before = [shift(at, -k) for k in (1, 2, 3)]
        # 三个月都有成交、选的这个月还在交易的才参加排名
        rank = sorted(
            (s for s, v in volume.items() if at in v and all(m in v for m in before)),
            key=lambda s: (-sum(volume[s][m] for m in before), s),
        )
        current = set(rank[:enter]) | (current & set(rank[:leave]))
        for s in current:
            span = months(at, min(shift(at, 5), last))
            members.setdefault(s, []).extend(m for m in span if m in volume[s])
        at = shift(at, 6)
    return dict(sorted(members.items()))


# ---- 从币安取成交额 ----


def _month(ms: int) -> str:
    return datetime.fromtimestamp(ms / 1000, UTC).strftime("%Y-%m")


def all_symbols(client: httpx.Client) -> list[str]:
    """数据站上出现过的全部 USDT 永续，含已下市的。"""
    ns, out, marker = "{http://s3.amazonaws.com/doc/2006-03-01/}", [], ""
    prefix = BASE.split("data.binance.vision/")[1] + "/klines/"
    while True:
        page = client.get(LISTING, params={"delimiter": "/", "prefix": prefix, "marker": marker})
        root = ElementTree.fromstring(page.raise_for_status().content)
        out += [e.text.split("/")[-2] for e in root.iter(f"{ns}Prefix") if e.text != prefix]
        if root.findtext(f"{ns}IsTruncated") != "true":
            return sorted(s for s in out if s.endswith("USDT") and s.isascii())
        marker = root.findtext(f"{ns}NextMarker")


def monthly_volume(client: httpx.Client, symbol: str) -> dict[str, float]:
    # 一次 99 根的权重是 1，1000 根是 5，每分钟上限 2400：九百多个品种一起取，差别就是会不会被限频。
    # 被限频（429）或封 IP（418）就报错停下，不重试：接着发请求只会封得更久。
    params = {"symbol": symbol, "interval": "1M", "startTime": _month_ms("2020-01"), "limit": 99}
    r = client.get(f"{REST}/klines", params=params)
    if r.status_code == 200:
        return {_month(k[0]): float(k[7]) for k in r.json() if float(k[7]) > 0}
    if r.status_code != 400 or r.json().get("code") != -1121:
        r.raise_for_status()
    # 接口不认识这个品种：早就下市了，只有数据站上有
    out = {}
    for month in months("2020-01", _month(int(datetime.now(UTC).timestamp() * 1000))):
        r = client.get(f"{BASE}/klines/{symbol}/1d/{symbol}-1d-{month}.zip")
        if r.status_code == 404:
            continue
        z = zipfile.ZipFile(io.BytesIO(r.raise_for_status().content))
        rows = csv.reader(io.StringIO(z.read(z.namelist()[0]).decode()))
        if total := sum(float(row[7]) for row in rows if row[0].isdigit()):
            out[month] = total
    return out


def main() -> None:
    with httpx.Client(timeout=30, follow_redirects=True) as client, ThreadPoolExecutor(8) as pool:
        info = {s["symbol"]: s for s in client.get(f"{REST}/exchangeInfo").raise_for_status().json()["symbols"]}  # fmt: skip
        coins = [
            s for s in all_symbols(client)
            if s not in NOT_COINS and info.get(s, {"underlyingType": "COIN"})["underlyingType"] == "COIN"
        ]  # fmt: skip
        jobs = [pool.submit(monthly_volume, client, s) for s in coins]
        try:
            volume = {s: j.result() for s, j in zip(coins, jobs, strict=True)}
        except BaseException:
            pool.shutdown(cancel_futures=True)  # 一个失败，排着队的都不再发
            raise
    write(volume, info, _month(int(datetime.now(UTC).timestamp() * 1000)))


def write(volume: dict[str, dict[str, float]], info: dict[str, dict], this_month: str) -> None:
    for s, i in info.items():
        if s in volume and i["status"] != "TRADING":  # 下架以后的月份不算
            volume[s] = {m: v for m, v in volume[s].items() if m <= _month(i["deliveryDate"])}
    last = shift(this_month, -1)
    members = select(volume, last)
    doc = {
        "comment": "由 research/data/universe.py 生成，不手改。品种 → 在名单里的月份。",
        "rule": {"enter": ENTER, "leave": LEAVE, "first": FIRST, "last": last},
        "members": members,
    }
    text = json.dumps(doc, ensure_ascii=False, indent=1)
    OUT.write_text(text + "\n")
    print(
        f"{len(volume)} 个币里选出 {len(members)} 个，共 {sum(map(len, members.values()))} 个币月"
    )


if __name__ == "__main__":
    main()
