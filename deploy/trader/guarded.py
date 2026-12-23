"""有实盘账户，就必须有守护进程看着同一个账户。由 activate.sh 在换程序之前调用。

python3 guarded.py /etc/quant

实盘账户不在 guard.json 里就报错退出。都在，而且有 guard.json，打印 yes；只有模拟盘、没有 guard.json，什么都不打印。
"""

import json
import sys
from pathlib import Path


def accounts(path: Path) -> list[dict]:
    return json.loads(path.read_text())["accounts"]


folder = Path(sys.argv[1])
guard = folder / "guard.json"
live = {a["account_id"] for a in accounts(folder / "trader.json") if a.get("mode") == "live"}
watched = {a["account_id"] for a in accounts(guard)} if guard.exists() else set()
if live - watched:
    sys.exit(f"实盘账户 {sorted(live - watched)} 不在 {guard} 里")
if guard.exists():
    print("yes")
