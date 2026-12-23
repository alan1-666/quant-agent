"""Python 写、C++ 读的约定。夹具在 libs/approval/test/fixtures/python，C++ 那边的 ApprovalInterop 读同一份。

夹具用一把「仅测试」的钥匙签，私钥签完就丢了，仓库里只有公钥。格式改了要重新生成：
    uv run python -m tests.approval.test_interop
"""

import json
from pathlib import Path

from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey, Ed25519PublicKey

from research.approval import keys
from research.live import pull

ROOT = Path(__file__).parents[2] / "libs/approval/test/fixtures/python"
WASM = b"\0asm fake strategy"
SHA = "e76f4b219c3954a03390e17e729c01891ba67e2c57aabf68b9a2c019a8cd4435"  # shasum -a 256 算的
ISSUED = 1_800_000_000_000_000_000
PAYLOAD = keys.make_payload(
    sha256=SHA, stage="LIVE_SMALL", strategy_id=2, account_id=7, max_capital=50_012_345_678, max_leverage_bp=20_000,
    issued_at_ns=ISSUED, expires_at_ns=ISSUED + 90 * 86_400 * 10**9,
)  # fmt: skip


def deployment(strategy_id: int, stage: str, approval: dict | None) -> dict:
    """store.deployments 返回的一行。"""
    return {
        "strategy_id": strategy_id, "candidate_id": 10 + strategy_id, "stage": stage, "wasm_sha256": SHA,
        "paper_account_id": 100 + strategy_id, "capital": 10_000 * 10**8, "leverage_bp": 10_000,
        "instruments": [1, 2], "demoted_at": None, **(approval or dict.fromkeys(("payload", "signature", "key_id"))),
    }  # fmt: skip


def test_fixture_is_what_the_code_writes_today():
    """格式变了而夹具没重新生成，这里会先红。"""
    public = (ROOT / "public_key.txt").read_text().split()[0]
    signed = json.loads((ROOT / "strategies.d/2/approval.json").read_text())
    assert signed["payload"] == PAYLOAD and signed["key_id"] == keys.key_id(public)
    Ed25519PublicKey.from_public_bytes(bytes.fromhex(public)).verify(
        bytes.fromhex(signed["signature"]), PAYLOAD.encode()
    )
    for sid, stage, approval in ((1, "PAPER", None), (2, "LIVE_SMALL", signed)):
        manifest, approved = pull.wanted(deployment(sid, stage, approval))
        folder = ROOT / "strategies.d" / str(sid)
        assert (folder / "manifest.json").read_bytes() == manifest
        assert (folder / "strategy.wasm").read_bytes() == WASM
        assert (approved is None) == (sid == 1)
        assert approved is None or (folder / "approval.json").read_bytes() == approved
    assert pull.last_demotion(ROOT, 2) == ISSUED - 1


if __name__ == "__main__":
    key = Ed25519PrivateKey.generate()
    (ROOT / "strategies.d").mkdir(parents=True, exist_ok=True)
    (ROOT / "demotions").mkdir(exist_ok=True)
    (ROOT / "public_key.txt").write_text(
        f"{keys.public_hex(key.public_key())}\n仅测试用的公钥。对应的私钥没有保存，不要写进任何交易机的配置。\n"
    )
    for sid, stage, approval in ((1, "PAPER", None), (2, "LIVE_SMALL", keys.sign(key, PAYLOAD))):
        manifest, approved = pull.wanted(deployment(sid, stage, approval))
        files = {"manifest.json": manifest, "strategy.wasm": WASM}
        pull.write_strategy(
            ROOT / "strategies.d" / str(sid),
            files | ({"approval.json": approved} if approved else {}),
        )
    pull.record_demotion(ROOT, 2, ISSUED - 1)
