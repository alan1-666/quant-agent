"""用官方 Python SDK 签一批动作，给 sign_test.cpp 逐字节对照。

重新生成（种子固定，结果应该和仓库里的一字不差）：

uv run --no-project --with hyperliquid-python-sdk==0.24.1 --with eth-account==0.13.7 \
    python libs/venues/hyperliquid/test/gen_sdk_vectors.py > libs/venues/hyperliquid/test/sdk_vectors.txt

私钥是 SDK 自己的测试（tests/signing_test.py）里公开的那把，vault 地址也取自那里。
每行：sign <主网 1 或测试网 0> <动作的哈希> <POST /exchange 的正文>，或者 num <整数> <小数位> <SDK 的写法>。
"""

import json
import random

import eth_account
from hyperliquid.utils.signing import (
    action_hash,
    float_to_wire,
    order_request_to_order_wire,
    order_wires_to_order_action,
    sign_l1_action,
)
from hyperliquid.utils.types import Cloid

WALLET = eth_account.Account.from_key("0x" + "0123456789" * 6 + "0123")
VAULT = "0x1719884eb866cb12b2287399b15f7db5e7d775ea"
TAG = 0x7175616E74000001 << 64

rng = random.Random(20261223)


def emit(action: dict, nonce: int, vault: str | None, expires: int | None, mainnet: bool) -> None:
    signature = sign_l1_action(WALLET, action, vault, nonce, expires, mainnet)
    # 和 Exchange._post_action 里的一样
    body = {
        "action": action,
        "nonce": nonce,
        "signature": signature,
        "vaultAddress": vault,
        "expiresAfter": expires,
    }
    digest = "0x" + action_hash(action, vault, nonce, expires).hex()
    print("sign", int(mainnet), digest, json.dumps(body, separators=(",", ":")))


def cloid() -> Cloid:
    return Cloid.from_int(TAG | rng.getrandbits(rng.choice([8, 32, 64])))


def order(tif: str, with_cloid: bool) -> dict:
    decimals = rng.randint(0, 5)
    price_decimals = 6 - decimals
    return order_request_to_order_wire(
        {
            "coin": "",
            "is_buy": rng.random() < 0.5,
            "sz": rng.randint(1, 10 ** rng.randint(1, 8)) / 10**decimals,
            "limit_px": float(f"{rng.randint(1, 99999) / 10 ** rng.randint(0, price_decimals)}"),
            "order_type": {"limit": {"tif": tif}},
            "reduce_only": rng.random() < 0.5,
            "cloid": cloid() if with_cloid else None,
        },
        rng.choice([0, 1, 127, 128, 255, 256, 70000]),
    )


def context() -> tuple:
    # 小编号和大编号的 msgpack 长度不同，都要有
    nonce = rng.choice([0, 1, 1677777606040, 1798040700000 + rng.randint(0, 10**9)])
    expires = rng.choice([None, nonce + 5000])
    return nonce, rng.choice([None, VAULT]), expires, rng.random() < 0.5


for _ in range(60):
    orders = [
        order(rng.choice(["Alo", "Ioc"]), rng.random() < 0.8)
        for _ in range(rng.choice([1, 1, 2, 20]))
    ]
    emit(order_wires_to_order_action(orders, None, "na"), *context())
for _ in range(20):
    emit(
        {
            "type": "cancelByCloid",
            "cancels": [{"asset": rng.randint(0, 300), "cloid": cloid().to_raw()}],
        },
        *context(),
    )
for _ in range(20):
    cancels = [
        {"a": rng.randint(0, 300), "o": rng.getrandbits(40)} for _ in range(rng.choice([1, 3, 40]))
    ]
    emit({"type": "cancel", "cancels": cancels}, *context())
for _ in range(10):
    emit({"type": "scheduleCancel", "time": 1798040700000 + rng.randint(0, 10**9)}, *context())
    emit({"type": "scheduleCancel"}, *context())
for _ in range(300):
    exp = rng.randint(0, 6)
    # 不超过一千万：SDK 用 double 打印 8 位小数，再大它自己就带浮点误差了（876647256.95000005）
    raw = rng.randint(1, 10 ** rng.randint(1, 4 + exp)) * 10 ** rng.randint(0, 3)
    print("num", raw, exp, float_to_wire(raw / 10**exp))
