"""批准用的钥匙：生成、读取、签名（架构文档 D15）。

私钥只在开发机上，存成带口令加密的 PEM，权限 600；口令每次手输，不缓存，也不从环境变量里读。
交易机只有公钥，写在它自己的配置里，不从登记库拿：登记库被攻破时，公钥不能跟着被换掉。
"""

import hashlib
import json
import os
import stat
from pathlib import Path

from cryptography.hazmat.primitives import serialization as ser
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey, Ed25519PublicKey

REPO = Path(__file__).resolve().parents[2]
DEFAULT_KEY = Path.home() / ".config/quant/approval_key.pem"
PASSPHRASE_MIN = 12  # PEM 的口令派生不算慢，太短的口令拿到文件就能试出来
PURPOSE = "quant-strategy-approval"  # 写进被签的内容：这把钥匙签的别的东西不能拿来冒充批准


def public_hex(key: Ed25519PublicKey) -> str:
    """32 字节原始公钥的十六进制，交易机的配置里写的就是它。"""
    return key.public_bytes(ser.Encoding.Raw, ser.PublicFormat.Raw).hex()


def key_id(public: str) -> str:
    """公钥编号：原始公钥的 sha256 的前 16 个十六进制字符。"""
    return hashlib.sha256(bytes.fromhex(public)).hexdigest()[:16]


def generate(path: Path, passphrase: str) -> str:
    """生成一把新钥匙，写到 path，返回公钥。文件已经存在就报错，不覆盖。"""
    if path.resolve().is_relative_to(REPO):
        raise ValueError("私钥不能放在仓库目录里")
    if len(passphrase) < PASSPHRASE_MIN:
        raise ValueError(f"口令至少 {PASSPHRASE_MIN} 个字符")
    key = Ed25519PrivateKey.generate()
    pem = key.private_bytes(
        ser.Encoding.PEM,
        ser.PrivateFormat.PKCS8,
        ser.BestAvailableEncryption(passphrase.encode()),
    )
    path.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    # 创建时就是 600，不留「先建好再改权限」的空档；写进去的已经是密文
    with open(os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "wb") as f:
        f.write(pem)
    return public_hex(key.public_key())


def load(path: Path, passphrase: str) -> Ed25519PrivateKey:
    mode = path.lstat().st_mode
    if not stat.S_ISREG(mode) or mode & 0o077:
        raise ValueError(f"{path} 必须是普通文件，而且只有自己能读（权限 600）")
    try:
        key = ser.load_pem_private_key(path.read_bytes(), passphrase.encode())
    except TypeError:
        raise ValueError(f"{path} 没有用口令加密，不用它签名") from None
    except ValueError:
        raise ValueError("口令不对，或者私钥文件坏了") from None
    if not isinstance(key, Ed25519PrivateKey):
        raise ValueError(f"{path} 不是 Ed25519 私钥")
    return key


def make_payload(
    *, sha256: str, stage: str, strategy_id: int, account_id: int,
    max_capital: int, max_leverage_bp: int, issued_at_ns: int, expires_at_ns: int,
) -> str:  # fmt: skip
    """被签的内容。只有 ASCII。从这里出来以后一路原样保存，验签用的就是这些字节，谁都不重新序列化。"""
    return json.dumps({
        "purpose": PURPOSE, "version": 1, "sha256": sha256, "stage": stage, "strategy_id": strategy_id,
        "account_id": account_id, "max_capital": max_capital, "max_leverage_bp": max_leverage_bp,
        "issued_at_ns": issued_at_ns, "expires_at_ns": expires_at_ns,
    }, separators=(",", ":"))  # fmt: skip


def sign(key: Ed25519PrivateKey, payload: str) -> dict:
    """approval.json 的内容。"""
    return {
        "payload": payload,
        "signature": key.sign(payload.encode("ascii")).hex(),
        "key_id": key_id(public_hex(key.public_key())),
    }
