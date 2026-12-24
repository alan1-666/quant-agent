#!/bin/bash
# 运维命令。在交易机上跑，或者在自己电脑上加 --host 经 SSH 跑。
#
#   qctl.sh [--host <ssh 别名>] [--yes] <命令> [--scope <范围>]
#
#   status        看现在的状态：账户、持仓、熔断、守护进程
#   halt          停机：撤掉挂单，不再发单，持仓留着
#   reduce-only   只许减仓
#   flatten       平掉持仓，并且锁住不再开仓
#   resume        放开前三个，还有风控规则触发的熔断。只放开写明的那一级：锁在 account:101 的，
#                 --scope all 放不开它。照 status「熔断」表里的范围一个个写。做完还有别的锁着会列出来，算没做成
#   disable       停用一个策略。注意它会先平仓
#   enable        重新启用，会重新加载策略模块
#   trip          叫守护进程马上绕过 trader 撤单平仓，并锁住。trader 没反应时用
#   reset         解开守护进程的锁，当日亏损从现在的权益重新算。要用 root 跑：口令在守护自己的目录里。
#                 它平过仓的话，还要 systemctl restart quant-trader，再 resume：trader 本地记的还是平仓前的持仓，
#                 重启才会按交易所的实际持仓接管
#
# 范围：all、venue:<场所>、account:<号>、strategy:<号>。enable 和 disable 只能是 strategy，trip 和 reset 只能是 account 或 all。
# 会动持仓的、会放开风控的（flatten、disable、trip、resume、reset）要输入 yes 确认，加 --yes 跳过。
# 退出码：0 做了，1 没做成，2 写法不对。
set -euo pipefail

usage() {
    echo "$1" >&2
    echo "用法：qctl.sh [--host <ssh 别名>] [--yes] status | <命令> --scope all|venue:…|account:…|strategy:…（说明在文件开头）" >&2
    exit 2
}

confirm() {
    [ -t 0 ] || { echo "这条命令要确认，而这里没有终端可以问。确定要做就加 --yes" >&2; exit 1; }
    echo "$1"
    read -r -p "输入 yes 继续：" answer
    [ "$answer" = yes ] || { echo "没有做"; exit 1; }
}

# 发一条命令：端口，要不要口令。cmd 和 scope 前面都按白名单查过，拼不出别的东西。
# 口令走标准输入给 curl，不写在参数里：别的用户用 ps 看得到参数
post() {
    local out secret=""
    if [ -n "${2:-}" ]; then
        secret=$(cat "$2") || { echo "没做成：读不到守护进程的口令。要在交易机上用 root 跑，而且守护进程要起来过" >&2; exit 1; }
    fi
    out=$(printf '{"cmd":"%s","scope":"%s"%s}' "$cmd" "$scope" "${secret:+,\"token\":\"$secret\"}" |
        curl -sS -m 10 -w '\n%{http_code}' -H 'Content-Type: application/json' -d @- "http://127.0.0.1:$1/cmd") ||
        { echo "没做成：127.0.0.1:$1 没有应答" >&2; exit 1; }
    [ "${out##*$'\n'}" = 200 ] || { echo "没做成：${out%%$'\n'*}" >&2; exit 1; }
    echo "已执行：$cmd $scope"
}

# resume 只动写明的那一级。别的级还锁着、或者原因还在马上又锁上了，策略照样动不了，不能只说一句「已执行」
still_locked() {
    sleep 1 # 命令要排队，条件还在的话下一个节拍又会锁上。等它定下来再看
    python3 - "$trader" "$scope" <<'PY'
import json, sys, urllib.request

port, scope = sys.argv[1:]
try:
    with urllib.request.urlopen(f"http://127.0.0.1:{port}/state", timeout=5) as r:
        t = json.load(r)
except OSError as e:
    sys.exit(f"命令发出去了，但是问不到现在的状态，不知道放开没有：{e}")
locked = {c["scope"]: c for c in t["circuits"] if c["latched"] != "active"}
left = set()
for a in t["accounts"] if locked else []:
    levels = {"all", f"venue:{a['venue']}", f"account:{a['account_id']}", f"strategy:{a['strategy_id']}"}
    if scope in levels:
        left |= levels & locked.keys()
if left:
    print(f"没有全放开，{scope} 下面的策略还被这些锁着。每一条查清原因以后，照这个范围再 resume：", file=sys.stderr)
    for s in sorted(left):
        print(f"  --scope {s}    {locked[s]['latched']}，原因 {locked[s]['reason']}", file=sys.stderr)
        if locked[s]["reason"] == "reconcile_diff":
            print("    本地记的和交易所的持仓对不上，守护进程平过仓就会这样，光 resume 会马上又锁上。先确认交易所那边是对的，"
                  "在交易机上 systemctl restart quant-trader，等它接管完，再 resume", file=sys.stderr)
    sys.exit(1)
PY
}

status() {
    python3 - "$trader" "$guard" <<'PY'
import json, sys, time, unicodedata, urllib.request

def table(title, head, rows):
    if not rows:
        return print(f"\n{title}：没有")
    print(f"\n{title}")
    rows = [head] + [["-" if c is None else str(c) for c in r] for r in rows]
    size = lambda s: sum(2 if unicodedata.east_asian_width(c) in "WF" else 1 for c in s)
    width = [max(map(size, column)) for column in zip(*rows)]
    for r in rows:
        print("  " + "  ".join(c + " " * (w - size(c)) for c, w in zip(r, width)).rstrip())

def fetch(name, port):
    try:
        with urllib.request.urlopen(f"http://127.0.0.1:{port}/state", timeout=5) as r:
            return json.load(r)
    except (OSError, ValueError) as e:
        print(f"\n{name}没有应答（127.0.0.1:{port}）：{e}")

def change(now, then):  # 只给人看个大概，不拿去算钱
    return f"{(float(now) / float(then) - 1) * 100:+.2f}%" if now and then and float(then) else None

STATE = {"active": "正常", "reduce_only": "只许减仓", "halted": "停机", "flatten": "平仓", "unavailable": "场所不可用"}
PHASE = {"reconciling": "接管中", "waiting_target": "等第一个目标", "active": "正常"}
MODE = {"live": "实盘", "paper": "模拟"}
t = fetch("trader ", sys.argv[1])
if t:
    print(f"trader  构建 {t['build'][:12]}，启动了 {(t['now_ns'] - t['boot_ns']) / 3.6e12:.1f} 小时")
    table("账户", ["账户", "策略", "场所", "类型", "状态", "阶段", "权益", "今天", "离峰值", "停用"], [
        [a["account_id"], a["strategy_id"], a["venue"], MODE.get(a["mode"], a["mode"]), STATE.get(a["state"], a["state"]),
         PHASE.get(a["phase"], a["phase"]), a["equity"], change(a["equity"], a["day_start"]), change(a["equity"], a["peak"]),
         "是" if a["disabled"] else ""] for a in t["accounts"]])
    table("持仓", ["账户", "品种", "数量", "占资金", "和交易所差"], [
        [p["account_id"], p["symbol"], p["position"], f"{p['weight'] * 100:.1f}%", p["venue_diff"]] for p in t["positions"]])
    table("熔断", ["范围", "锁住", "自动", "原因"], [
        [c["scope"], STATE.get(c["latched"], c["latched"]), STATE.get(c["automatic"], c["automatic"]), c["reason"]] for c in t["circuits"]])
g = fetch("守护进程", sys.argv[2])
if g:
    print(f"\n守护进程  启动了 {(g['now_ns'] - g['start_ns']) / 3.6e12:.1f} 小时" + ("，存不了盘" if g["state_save_failing"] else ""))
    table("它自己查到的账户", ["账户", "场所", "查询", "几秒前", "权益", "当日亏损", "锁住", "持仓"], [
        [a["account_id"], a["venue"], "正常" if a["ok"] else a["error"], a["last_ok_age_seconds"], a["equity"],
         f"{float(a['day_loss_ratio']) * 100:.2f}%", a["reason"] if a["tripped"] else "", "、".join(f"{p['symbol']} {p['qty']}" for p in a["positions"])]
        for a in g["accounts"]])
sys.exit(not (t and g))
PY
}

main() {
    local host="" yes="" cmd="" scope="" number='(0|[1-9][0-9]{0,9})'
    export no_proxy='*' # 只连本机，环境里设了代理也不走
    trader=${QCTL_TRADER_PORT:-8088} guard=${QCTL_GUARD_PORT:-8089} # 改这三个只给测试用
    local token=${QCTL_RESET_TOKEN:-/var/lib/quant-guard/reset_token}
    while [ $# -gt 0 ]; do
        case $1 in
            --yes) yes=1 ;;
            --host | --scope)
                [ $# -ge 2 ] || usage "$1 后面要跟一个值"
                if [ "$1" = --host ]; then host=$2; else scope=$2; fi
                shift
                ;;
            status | halt | reduce-only | flatten | resume | enable | disable | trip | reset)
                [ -z "$cmd" ] || usage "一次只能做一件事"
                cmd=$1
                ;;
            *) usage "不认识：$1" ;;
        esac
        shift
    done

    # 范围只认这几种写法。后面要拿它拼 JSON、拼远端的命令行，所以在这里就挡干净
    local allowed
    case $cmd in
        "") usage "没有写命令" ;;
        status) allowed='' ;;
        enable | disable) allowed="strategy:$number" ;;
        trip | reset) allowed="all|account:$number" ;;
        *) allowed="all|venue:(binance_um|hyperliquid|uniswap_v3_arb)|(account|strategy):$number" ;;
    esac
    [[ $scope =~ ^($allowed)$ ]] || usage "$cmd 的 --scope 不对：「${scope}」"

    if [ -z "$yes" ]; then
        case $cmd in
            flatten) confirm "${host:+在 $host 上}平掉 $scope 的全部持仓，并锁住不再开仓。" ;;
            disable) confirm "${host:+在 $host 上}停用 ${scope}。它的持仓会先平掉。" ;;
            trip) confirm "${host:+在 $host 上}让守护进程绕过 trader，撤掉 $scope 的全部挂单、平掉全部持仓，并锁住。" ;;
            resume) confirm "${host:+在 $host 上}放开 $scope 这一级的熔断（锁在别的范围上的不动），策略会重新开仓。因为回撤锁住的，最高点会改成现在的权益，从这里重新算。先确认触发它的原因已经查清。" ;;
            reset) confirm "${host:+在 $host 上}解开守护进程对 $scope 的锁，当日亏损从现在的权益重新算。先确认原因已经查清。" ;;
        esac
    fi

    if [ -n "$host" ]; then
        # 把这个脚本自己送过去跑，远端不用装，两边也不会是不同的版本。参数都查过了，没有要转义的字符
        [[ $host =~ ^[A-Za-z0-9_][A-Za-z0-9_.@-]*$ ]] || usage "--host 要写 ~/.ssh/config 里的别名：「${host}」"
        exec ssh -- "$host" "bash -s -- --yes $cmd${scope:+ --scope $scope}" <"$0"
    fi
    case $cmd in
        status) status ;;
        trip) post "$guard" ;;
        reset) post "$guard" "$token" ;;
        *)
            post "$trader"
            [ "$cmd" != resume ] || still_locked
            ;;
    esac
}

# 放在最后一行：经 SSH 送过去时万一断在半路，就什么都不会做
main "$@"
