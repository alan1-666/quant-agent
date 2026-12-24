import json
from pathlib import Path

from tests.approval.conftest import conn, paper  # noqa: F401

REPO = Path(__file__).resolve().parents[2]


def fake_trader_config(root: Path) -> dict:
    """样例配置，目录换到 root 下面，只留币安和它的模拟账户，行情换成假的：测试不联网。"""
    config = json.loads((REPO / "config/trader.example.json").read_text())
    venue, account = config["venues"][0], config["accounts"][0]
    assert venue["name"] == account["venue"] == "binance_um"
    dirs = {k: str(root / k) for k in ("strategies_dir", "state_dir", "record_dir", "results_dir")}
    return config | dirs | {
        "refdata": str(REPO / config["refdata"]), "admin_port": 0, "min_free_gb": 0,
        # 样例里的历史是给真网关的，它一页页地取。假网关一口气全发出来，太长会把去策略线程的队列挤爆。种子策略只要 7 天
        "history_minutes": 10_200,
        # 其余照抄样例：以后加了必填项，这里不用跟着改
        "venues": [venue | {"gateway": "fake", "options": {"poll_ms": 200}}], "accounts": [account],
    }  # fmt: skip
