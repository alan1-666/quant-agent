#!/bin/bash
# 在交易机上以 root 跑，把自己所在的这一版换上去。由 deploy.sh 调用，部署和回滚都是它。
# 前半截只检查，不过就停，什么都没动。后半截换程序，换完不正常就自己退回原来那版。
set -euo pipefail
umask 022
release=$(cd "$(dirname "$0")/../../.." && pwd -P)
here=$release/app/deploy/trader
name=releases/$(basename "$release")
log=/var/log/quant-activate.log
cd /

die() { echo "没有换：$*" >&2; exit 1; }
need() { [ -f "$1" ] || die "没有 ${1}（${2}）"; }
owned() { # 文件 属主 说明
    need "$1" "$3"
    case "$(stat -c '%U %a' "$1")" in "$2 600" | "$2 400") ;; *) die "$1 要属于 ${2}，权限 600" ;; esac
    ! grep -q '^[^#]*=.*<' "$1" || die "$1 里还有没填的 <…>"
}

# 连接断过的话，上一次可能还在后面接着做（见下面「换程序」）。两个一起换会互相覆盖。
# 每周的定时重启（quant-restart.service）锁的也是这个文件，不会撞上部署
exec 9>>"$log"
flock -n 9 || die "上一次还没换完，等它：tail -f $log"

echo "== 检查 $(basename "$release" | cut -c1-12)"
for c in prometheus promtool grafana-server chronyc ufw; do
    command -v "$c" >/dev/null || die "没有 ${c}，先跑 deploy/trader/setup.sh"
done
need /etc/quant/trader.json "交易进程的配置，样例 deploy/trader/trader.example.json"
need /etc/quant/db_tunnel.conf "数据库隧道，样例 deploy/research/db_tunnel.conf.example"
need /etc/quant/db_tunnel_known_hosts "研究机的主机公钥，要和研究机上的核对过"
owned /etc/quant/db_tunnel_key quant-trader "数据库隧道的私钥"
owned /etc/quant/sync.env root "登记库的连接串，样例 deploy/trader/sync.env.example"
owned /etc/quant/grafana.env root "网页密码和 Telegram，样例 deploy/research/grafana.env.example"
for f in /etc/quant/secrets/*; do # 只看有没有、权限对不对，不看内容；内容由下面两个程序自己验
    [ -e "$f" ] || continue
    case "$(stat -c '%U %a' "$f")" in
        "quant-trader 600" | "quant-trader 400" | "quant-guard 600" | "quant-guard 400") ;;
        *) die "$f 要属于 quant-trader 或 quant-guard，权限 600" ;;
    esac
done
# 有实盘账户，就必须有守护进程看着同一个账户，两份配置逐项比。只有模拟盘时可以没有 guard.json
guard=$(python3 "$here/guarded.py" /etc/quant) || die "实盘账户没有守护进程看着，原因在上面"
# 用目标版本自己的检查，以运行时的用户去查：权限不对在这里就会露出来。不联网，不碰正在跑的进程
runuser -u quant-trader -- "$release/bin/trader" --config /etc/quant/trader.json --check || die "trader --check 没过"
[ -z "$guard" ] || runuser -u quant-guard -- "$release/bin/risk_guard" --config /etc/quant/guard.json --check || die "risk_guard --check 没过"
promtool check config --syntax-only "$here/prometheus.yml" >/dev/null || die "Prometheus 的配置不对"

old=$(readlink /opt/quant/current || true)
switch() { # 改名是原子的：任何时刻 current 不是旧的就是新的
    ln -sfn "$1" /opt/quant/current.new
    mv -fT /opt/quant/current.new /opt/quant/current
}
units() { # 单元跟着程序走，退回时也要换回去：起不来的原因可能就在新单元里
    local from=$1/app/deploy/trader/systemd f u
    for f in "$from"/quant-*; do install -m 644 "$f" /etc/systemd/system/; done
    for u in prometheus prometheus-node-exporter grafana-server; do
        install -d -m 755 "/etc/systemd/system/$u.service.d"
        install -m 644 "$from/$u.conf" "/etc/systemd/system/$u.service.d/quant.conf"
    done
    systemctl daemon-reload
}
why=""
wait_ready() { # 要连着几次都好 最多看几次（隔一秒） 端口 ready.py 的参数。没好的原因留在 why 里
    local good=0 i out
    for ((i = 0; i < $2; i++)); do
        if out=$(curl -fsS -m 5 "http://127.0.0.1:$3/metrics" 2>/dev/null | python3 "$here/ready.py" "${@:4}"); then
            good=$((good + 1))
            [ "$good" -lt "$1" ] || return 0
        else
            good=0 why=$out
        fi
        sleep 1
    done
    return 1
}
trader_ready() { # 应答的要真的是 current 里那个程序，而且该接管的账户都接管完了
    wait_ready 5 120 8088 trader /etc/quant/trader.json "$(sha256sum /opt/quant/current/bin/trader | cut -d' ' -f1)"
}
back() {
    trap - EXIT
    set +e # 退回的每一步都要试，前一步没成也接着走
    say "不正常：$1"
    [ -n "$old" ] && [ "$old" != "$name" ] || die "没有别的版本可以退。先看 journalctl -u quant-trader -u quant-guard -n 50"
    switch "$old"
    units "/opt/quant/$old"
    [ -z "$guard" ] || systemctl restart quant-guard || say "旧的守护进程也没起来"
    systemctl restart quant-trader || say "旧的 trader 也没起来"
    trader_ready || say "旧的 trader 两分钟内也没有接管完：${why}。原因多半不在这次换的程序里"
    die "已经退回 ${old}。先看 journalctl -u quant-trader -u quant-guard -n 50"
}

# 从这里起不能停在半路。SSH 断了、有人按了 Ctrl-C，也要走到「换好了」或者「退回去了」：
# 不理会这几个信号；所有的输出进文件，要告诉人的再往这一头说一遍，说不出去就算了。
trap '' HUP INT PIPE
exec 3>&2 >>"$log" 2>&1
say() {
    echo "$*"
    echo "$*" >&3 2>/dev/null || true
}
die() { say "没有换：$*"; exit 1; }
# 没料到的失败会让脚本当场退出，也要走退回那条路
trap 'back "有一步没做成，看 $log 最后几行"' EXIT

say "== 换程序（$(date -u +%FT%TZ)，全部输出在 ${log}）"
units "$release"
switch "$name"
# 先守护、后 trader：任何时候至少有一个在看着账户。守护进程没起来，trader 就还是原来那个在跑
if [ -n "$guard" ]; then
    systemctl enable -q quant-guard
    systemctl restart quant-guard || back "守护进程没起来"
    wait_ready 1 60 8089 guard /etc/quant/guard.json || back "守护进程一分钟内没有查到全部账户：$why"
else
    systemctl disable -q --now quant-guard
fi
systemctl enable -q quant-trader
systemctl restart quant-trader || back "trader 没起来"
trader_ready || back "trader 两分钟内没有接管完：$why"
[ -z "$old" ] || [ "$old" = "$name" ] || ln -sfn "$old" /opt/quant/previous

# 程序已经好了，后面的没装完不退回，但是要说清楚：这时候可能没有告警
trap 'say "程序换好了，可是监控和定时任务没装完。看 $log 最后几行，修好再部署一次"' EXIT
say "== 定时任务和监控"
systemctl enable -q --now quant-db-tunnel.service quant-pull.timer quant-ship.timer quant-events.timer quant-cleanup.timer quant-restart.timer
systemctl restart quant-db-tunnel.service
install -m 644 "$here/prometheus.yml" /etc/prometheus/quant.yml
# 没有守护进程时不去抓它，也就不会为它告警
if [ -n "$guard" ]; then targets='[{"targets": ["127.0.0.1:8089"]}]'; else targets='[]'; fi
echo "$targets" >/etc/prometheus/quant-guard.json
# 看板和告警整个换掉。删掉的规则也要跟着没了，所以不能只往里加
rm -rf /etc/grafana/quant
cp -r "$here/grafana" /etc/grafana/quant
chown -R root:grafana /etc/grafana/quant
chmod -R u=rwX,g=rX,o= /etc/grafana/quant
systemctl enable -q prometheus prometheus-node-exporter grafana-server
systemctl restart prometheus prometheus-node-exporter grafana-server

# 只留当前和上一版
previous=$(readlink /opt/quant/previous || true)
for d in /opt/quant/releases/*/; do
    d=${d%/}
    [ "releases/${d##*/}" = "$name" ] || [ "releases/${d##*/}" = "$previous" ] || rm -rf "/opt/quant/releases/${d##*/}"
done
trap - EXIT
say "换好了：$(basename "$release" | cut -c1-12)${old:+，原来是 $(basename "$old" | cut -c1-12)}"
