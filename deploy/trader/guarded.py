"""有实盘账户，就必须有守护进程看着同一个账户。由 activate.sh 在换程序之前调用。

    python3 guarded.py /etc/quant

实盘账户不在 guard.json 里，或者两份配置说的不是同一个账户，就说出哪里不对，报错退出。
都对得上，而且有 guard.json，打印 yes；只有模拟盘、没有 guard.json，什么都不打印。

只比账户号不够：守护漏写了子账户、连着测试网，它自己不会报错，只会一直看着一个空账户，什么都不触发。
币安和 Uniswap 是哪个账户只写在凭证里，这里比不了，靠 ready.py 的「权益要大于 0」兜一下。
"""

import json
import sys
from pathlib import Path


def identity(account: dict, options: dict) -> dict[str, str | None]:
    """不碰凭证就看得出「是不是同一个账户」的几样。地址不分大小写，有没有 0x 都行。"""
    gateway = account.get("gateway", {})
    addresses = {k: gateway.get(k) for k in ("master", "sub_account")}
    return {"venue": account.get("venue"), "network": options.get("network")} | {
        k: v and v.lower().removeprefix("0x") for k, v in addresses.items()
    }


folder = Path(sys.argv[1])
trader = json.loads((folder / "trader.json").read_text())
path = folder / "guard.json"
guard = json.loads(path.read_text()) if path.exists() else {"accounts": []}
live = [a for a in trader["accounts"] if a.get("mode") == "live"]
watched = {a["account_id"]: a for a in guard["accounts"]}
if missing := sorted(a["account_id"] for a in live if a["account_id"] not in watched):
    sys.exit(f"实盘账户 {missing} 不在 {path} 里")

wrong = []
venues = {v["name"]: v.get("options", {}) for v in trader.get("venues", [])}
for a in live:
    other = watched[a["account_id"]]
    ours = identity(a, venues.get(a.get("venue"), {}))
    theirs = identity(other, other.get("options", {}))
    wrong += [f"账户 {a['account_id']} 的 {k}：trader.json 是 {ours[k]}，guard.json 是 {theirs[k]}" for k in ours if ours[k] != theirs[k]]  # fmt: skip
ports = trader.get("admin_port", 8088), guard.get("trader_port", 8088)  # 触发时叫停 trader 的端口
if live and ports[0] != ports[1]:
    wrong.append(
        f"trader.json 的 admin_port 是 {ports[0]}，guard.json 的 trader_port 是 {ports[1]}"
    )
if wrong:
    sys.exit("两份配置对不上，守护进程看不住：\n" + "\n".join(wrong))
if path.exists():
    print("yes")
