"""换完程序以后问一句：该看着的账户，都真的看着了吗。由 activate.sh 每秒调用一次，从标准输入读 /metrics。

    curl … :8088/metrics | python3 ready.py trader /etc/quant/trader.json <程序的 sha256>
    curl … :8089/metrics | python3 ready.py guard /etc/quant/guard.json

好了就退出码 0。没好就打印还差什么，退出码 1。
要逐个点名：刚启动时指标里一个账户都没有，这时候「没有哪个账户不对」也成立，等于没查。
"""

import json
import re
import sys
from pathlib import Path


def accounts(page: str, name: str) -> dict[int, str]:
    rows = re.findall(rf'^{name}\{{account="(\d+)"[^}}]*\}} (\S+)$', page, re.M)
    return {int(account): value for account, value in rows}


def trader(page: str, config: dict, build: str) -> str:
    """单看一次不够，activate.sh 要连着几秒都满足：第一次部署时没有名单，只能等策略线程把目录扫完。"""
    if f'quant_trader_info{{build="{build}"}} 1' not in page.splitlines():
        return "应答的不是刚换上的程序"
    # 就绪通知发出来以后，策略线程才开始加载策略，加载完之前心跳不动
    ages = re.findall(r"^quant_trader_heartbeat_age_seconds\{.*\} (\S+)$", page, re.M)
    if not ages or max(map(float, ages)) >= 3:
        return "有线程还没转起来"
    # trader 自己记的名单：哪些账户在它手里，可能有持仓。上一版退出时留下的，新的也要一个不少地接过来
    loaded = Path(config["state_dir"]) / "loaded.json"
    mine = {a["account_id"] for a in json.loads(loaded.read_text())} if loaded.exists() else set()
    phase = accounts(page, "quant_trader_phase")
    if missing := sorted(mine - phase.keys()):
        return f"账户 {missing} 还没有出现"
    if waiting := sorted(a for a, p in phase.items() if p == "0"):
        return f"账户 {waiting} 还没有接管完"
    return ""


def guard(page: str, config: dict) -> str:
    # 第一次查出结果之前，account_ok 可能已经是 1（先当成好的）。真的查到过才有权益这一行
    seen, ok = accounts(page, "quant_guard_equity"), accounts(page, "quant_guard_account_ok")
    watched = {a["account_id"] for a in config["accounts"]}
    if missing := sorted(a for a in watched if a not in seen or ok.get(a) != "1"):
        return f"账户 {missing} 没有查到"
    # 没有钱就没有当日参照点，也没有持仓，哪条规则都触发不了。多半是看错了账户，比如漏写子账户、用错了 Key
    if empty := sorted(a for a in watched if float(seen[a]) <= 0):
        return f"账户 {empty} 查到了，但是权益不大于 0：看的是不是有钱的那个账户"
    return ""


if __name__ == "__main__":
    which, path, *rest = sys.argv[1:]
    page = sys.stdin.read()
    why = {"trader": trader, "guard": guard}[which](page, json.loads(Path(path).read_text()), *rest) if page else "没有应答"  # fmt: skip
    print(why, end="")
    sys.exit(bool(why))
