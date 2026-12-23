"""用 eth-abi 和 eth-account 编一批兑换交易，给 calls_test.cpp 逐字节对照。

uv run --no-project --with eth-account==0.14.0 --with eth-abi==6.0.0 \
    python libs/venues/uniswap_v3/test/gen_calldata.py > libs/venues/uniswap_v3/test/calldata.txt

每行：方向 截止时间 数量 限额 收款地址 nonce 每单位最高价 优先费 gas上限 调用数据 交易哈希 已签名交易
私钥是 keccak256("quant-uniswap-test-key")，两边各自算，不写进夹具。
"""

import random

import eth_abi
from eth_account import Account
from eth_utils import keccak

ROUTER = "0x68b3465833fb72A70ecDF485E0e4C7bD8665Fc45"
WETH = "0x82aF49447D8a07e3bd95BD0d56f35241523fBab1"
USDC = "0xaf88d065e77c8cC2239327C5EDb3A432268e5831"
PARAMS = "(address,address,uint24,address,uint256,uint256,uint160)"

rng = random.Random(20261223)
account = Account.from_key(keccak(text="quant-uniswap-test-key"))
for i in range(20):
    buy = i % 2 == 0
    name = "exactOutputSingle" if buy else "exactInputSingle"
    pair = (USDC, WETH) if buy else (WETH, USDC)
    amount, limit = rng.getrandbits(rng.randint(1, 70)), rng.getrandbits(rng.randint(1, 60))
    deadline = 1_800_000_000 + rng.getrandbits(20)
    inner = keccak(text=f"{name}({PARAMS})")[:4] + eth_abi.encode(
        [PARAMS], [(*pair, 500, account.address, amount, limit, 0)]
    )
    data = keccak(text="multicall(uint256,bytes[])")[:4] + eth_abi.encode(
        ["uint256", "bytes[]"], [deadline, [inner]]
    )
    fee = rng.getrandbits(34) + 100
    tx = {
        "type": 2, "chainId": 42161, "nonce": rng.getrandbits(12), "maxFeePerGas": fee,
        "maxPriorityFeePerGas": rng.randint(0, 100), "gas": rng.getrandbits(21) + 21_000,
        "to": ROUTER, "value": 0, "data": data,
    }  # fmt: skip
    signed = account.sign_transaction(tx)
    print(
        "buy" if buy else "sell", deadline, amount, limit, account.address, tx["nonce"], fee,
        tx["maxPriorityFeePerGas"], tx["gas"], "0x" + data.hex(), "0x" + signed.hash.hex(),
        "0x" + signed.raw_transaction.hex(),
    )  # fmt: skip
