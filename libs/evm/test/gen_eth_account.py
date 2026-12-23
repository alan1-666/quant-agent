"""用 eth-account 随机造一批交易和签名，给 diff_test.cpp 逐字节对照。

eth-account 是以太坊基金会维护的 Python 实现，椭圆曲线走的是 eth-keys 的纯 Python 版本，
和我们用的 libsecp256k1 没有共用代码。重新生成（种子固定，结果应该和仓库里的一字不差）：

uv run --no-project --with eth-account==0.14.0 --with eth-keys==0.8.0 --with eth-abi==6.0.0 \
    python libs/evm/test/gen_eth_account.py > libs/evm/test/eth_account.txt

夹具里不放私钥：第 i 组的私钥是 keccak256("quant-evm-test-key-<i>")，两边各自算。
"""

import random

import eth_abi
from eth_account import Account
from eth_account.messages import encode_typed_data
from eth_keys import keys
from eth_utils import keccak, to_checksum_address

assert "NativeECCBackend" in repr(type(keys.PrivateKey(b"\1" * 32).backend))

rng = random.Random(20261223)


def key(i: int) -> bytes:
    return keccak(text=f"quant-evm-test-key-{i}")


def address() -> str:
    # 一部分带前导 0，编码时不能被去掉
    lead = rng.choice([0, 0, 0, 1, 3])
    return to_checksum_address(b"\0" * lead + rng.randbytes(20 - lead))


def number(max_bits: int) -> int:
    """各种长度都要有，不能总是接近上限的大数。"""
    return rng.getrandbits(rng.randint(0, max_bits))


def line(*items: object) -> None:
    print(*items)


# tx 编号 链号 nonce 优先费 总上限 gas 收款地址 金额 数据 交易哈希 发送地址
for i in range(240):
    size = rng.choice([0, 0, 0, 0, 1, 1, 4, 55, 56, 68, 68, 100, 228])
    fee = number(rng.choice([40, 64, 256]))
    tx = {
        "type": 2,
        "chainId": rng.choice([1, 42161, 8453, 421614, 1 + number(63)]),
        "nonce": number(rng.choice([8, 16, 63])),
        "maxPriorityFeePerGas": rng.randint(0, fee),
        "maxFeePerGas": fee,
        "gas": number(rng.choice([24, 63])),
        "to": address(),
        "value": number(rng.choice([1, 64, 256])),
        "data": rng.randbytes(size),
    }
    account = Account.from_key(key(i))
    signed = account.sign_transaction(tx)
    line(
        "tx",
        i,
        tx["chainId"],
        tx["nonce"],
        tx["maxPriorityFeePerGas"],
        tx["maxFeePerGas"],
        tx["gas"],
        tx["to"],
        tx["value"],
        "0x" + tx["data"].hex(),
        "0x" + signed.hash.hex(),
        account.address,
    )


def sign_typed(i: int, domain: dict, types: dict, message: dict) -> tuple[str, str, int]:
    signed = Account.sign_message(encode_typed_data(domain, types, message), key(i))
    return hex(signed.r), hex(signed.s), signed.v


# agent 编号 来源 connectionId r s v：Hyperliquid 下单签名的最后一步
AGENT = {
    "Agent": [{"name": "source", "type": "string"}, {"name": "connectionId", "type": "bytes32"}]
}
for i in range(20):
    source, connection = rng.choice("ab"), rng.randbytes(32)
    domain = {
        "name": "Exchange",
        "version": "1",
        "chainId": 1337,
        "verifyingContract": "0x" + "0" * 40,
    }
    signed = sign_typed(i, domain, AGENT, {"source": source, "connectionId": connection})
    line("agent", i, source, "0x" + connection.hex(), *signed)

# mail 编号 域名字 版本 链号 合约 发件人 地址 收件人 地址 内容 r s v：文字都写成 UTF-8 的十六进制
MAIL = {
    "Person": [{"name": "name", "type": "string"}, {"name": "wallet", "type": "address"}],
    "Mail": [
        {"name": "from", "type": "Person"},
        {"name": "to", "type": "Person"},
        {"name": "contents", "type": "string"},
    ],
}


def text() -> str:
    return "".join(rng.choices('abc XYZ019,()"\n量化é😀', k=rng.choice([0, 1, 5, 30, 60])))


def hexed(s: str) -> str:
    return "0x" + s.encode().hex()


for i in range(20):
    domain = {
        "name": text(),
        "version": text(),
        "chainId": number(63),
        "verifyingContract": address(),
    }
    sender, receiver = ({"name": text(), "wallet": address()} for _ in range(2))
    contents = text()
    signed = sign_typed(i, domain, MAIL, {"from": sender, "to": receiver, "contents": contents})
    line(
        "mail",
        i,
        hexed(domain["name"]),
        hexed(domain["version"]),
        domain["chainId"],
        domain["verifyingContract"],
        hexed(sender["name"]),
        sender["wallet"],
        hexed(receiver["name"]),
        receiver["wallet"],
        hexed(contents),
        *signed,
    )

# abi 函数名（没有就写 -）参数类型 值（逗号分隔，tuple 展开）编码结果
SINGLE = "((address,address,uint24,address,uint256,uint256,uint160))"
for i in range(36):
    name, types, values = [
        lambda: ("approve", "(address,uint256)", [address(), number(256)]),
        lambda: ("allowance", "(address,address)", [address(), address()]),
        lambda: ("balanceOf", "(address)", [address()]),
        lambda: (
            rng.choice(["exactInputSingle", "exactOutputSingle"]),
            SINGLE,
            [address(), address(), number(24), address(), number(256), number(256), number(160)],
        ),
        lambda: (
            "-",
            "(int256,int256,uint160,uint128,int24)",
            [
                number(127) * rng.choice([1, -1]),
                number(127) * rng.choice([1, -1]),
                number(160),
                number(128),
                number(23) * rng.choice([1, -1]),
            ],
        ),
        lambda: ("-", "(bool,bytes4)", [rng.randint(0, 1), rng.randbytes(4)]),
    ][i % 6]()
    args = [tuple(values)] if types == SINGLE else values
    parts = [types[1:-1]] if types == SINGLE else types[1:-1].split(",")
    encoded = eth_abi.encode(
        parts, [bool(a) if p == "bool" else a for p, a in zip(parts, args, strict=True)]
    )
    head = b"" if name == "-" else keccak(text=name + types)[:4]
    shown = ["0x" + v.hex().ljust(64, "0") if isinstance(v, bytes) else str(v) for v in values]
    line("abi", name, types, ",".join(shown), "0x" + (head + encoded).hex())
