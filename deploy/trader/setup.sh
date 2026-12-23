#!/bin/bash
# 把一台干净的 Ubuntu 24.04（x86-64）准备成交易机：装软件、建用户和目录、关端口、对时。
# 在交易机上以 root 跑，可以反复跑，跑第二遍什么都不变：
#     ssh <别名> 'bash -s' < deploy/trader/setup.sh
# 不碰凭证，也不启动交易。之后的步骤见 docs/notes/trade-host.md。
set -euo pipefail

die() { echo "停下了：$*" >&2; exit 1; }
step() { echo "== $*"; }

main() {
    # 别的版本包名、systemd 的选项都可能不一样，与其装到一半出错，不如一开始就停
    [ "$(id -u)" = 0 ] || die "要用 root 跑"
    . /etc/os-release
    [ "$ID $VERSION_ID" = "ubuntu 24.04" ] || die "只在 Ubuntu 24.04 上准备过，这台是 $ID $VERSION_ID"
    [ "$(uname -m)" = x86_64 ] || die "程序是给 x86-64 编的，这台是 $(uname -m)"
    export DEBIAN_FRONTEND=noninteractive

    step "防火墙：只留 SSH"
    # 最先做。后面的软件一装好就会自己监听端口，防火墙要在它们前面。
    # SSH 不一定在 22 端口，放错了会把自己关在外面，所以问 sshd 自己，再加上这次连接用的端口。
    # 不用 ufw limit：部署脚本会连着开好几条连接，会被它拦住。
    apt-get update -q
    apt-get install -y -q ufw
    ports=$(sshd -T | awk '$1 == "port" {print $2}')
    [ -n "$ports" ] || die "问不出 sshd 的端口，没有动防火墙"
    for p in $ports ${SSH_CONNECTION:+"${SSH_CONNECTION##* }"}; do ufw allow "$p/tcp" comment ssh >/dev/null; done
    ufw default deny incoming >/dev/null
    ufw default allow outgoing >/dev/null
    ufw --force enable >/dev/null

    step "对时"
    # 签名带时间戳，偏了会被交易所拒。chrony 只在启动后的头几次允许一步跳到位，之后都是慢慢调：
    # 时钟往回跳 5 秒以上，trader 会退出重来。chrony-wait 让开机时先对好表，再启动交易。
    apt-get install -y -q chrony
    grep -rqsE '^makestep +[0-9.]+ +[1-9]' /etc/chrony/ || die "chrony 的配置里没有「只在开头几次允许跳」（makestep 1 3），先查清楚"
    systemctl enable -q --now chrony.service
    systemctl enable -q chrony-wait.service

    step "系统用户"
    # 两个程序各用各的用户，互相读不到对方的凭证。都不能登录，也没有家目录
    for u in quant-trader quant-guard; do
        id -u "$u" >/dev/null 2>&1 || adduser --quiet --system --group --no-create-home --home /nonexistent --shell /usr/sbin/nologin "$u"
    done

    step "目录"
    # 程序和代码归 root，运行的用户改不了自己的程序。
    install -d -m 755 /opt/quant /opt/quant/releases /etc/quant
    # 711：能按名字打开属于自己的凭证，不能列出这里有什么
    install -d -m 711 /etc/quant/secrets
    install -d -o quant-trader -g quant-trader -m 700 /var/lib/quant /var/lib/quant/{strategies,state,record,results,journal}
    install -d -o quant-guard -g quant-guard -m 700 /var/lib/quant-guard
    # 固定的路径指向当前这一版。换版本只改 current 这一个链接，程序、代码、Python 环境一起换，不会错位
    for d in bin app venv; do ln -sfn "current/$d" "/opt/quant/$d"; done

    step "软件"
    # Prometheus 没有自己的 apt 源，用 Ubuntu 官方源里的。node exporter 报磁盘、时钟和服务状态。
    # 不装推荐包：里面有几个往别处写文件的定时任务，用不上
    apt-get install -y -q --no-install-recommends python3-venv ca-certificates curl openssh-client prometheus prometheus-node-exporter
    # Grafana 用官方源。密钥只对这一个源有效
    if [ ! -s /etc/apt/keyrings/grafana.asc ]; then
        install -d -m 755 /etc/apt/keyrings
        curl -fsS -o /etc/apt/keyrings/grafana.asc.new https://apt.grafana.com/gpg-full.key
        chmod 644 /etc/apt/keyrings/grafana.asc.new
        mv /etc/apt/keyrings/grafana.asc.new /etc/apt/keyrings/grafana.asc
    fi
    echo "deb [signed-by=/etc/apt/keyrings/grafana.asc] https://apt.grafana.com stable main" > /etc/apt/sources.list.d/grafana.list
    apt-get update -q
    apt-get install -y -q grafana
    # 系统包一装好就按默认配置启动、监听所有网卡。我们的配置由第一次部署放进去，在那之前先停着。
    # 已经部署过的不停：重复跑这个脚本不能把监控关掉
    for u in prometheus prometheus-node-exporter grafana-server; do
        [ -e "/etc/systemd/system/$u.service.d/quant.conf" ] || systemctl disable -q --now "$u.service"
    done

    step "系统设置"
    # 安全更新照常自动装，但不许它顺手重启交易进程。用了新的系统库的，挑时间自己重启
    install -d -m 755 /etc/needrestart/conf.d
    cat > /etc/needrestart/conf.d/quant.conf <<'CONF'
$nrconf{override_rc}{qr(^quant-)} = 0;
CONF
    # 日志最多占 2 GB，不和交易数据抢磁盘
    install -d -m 755 /etc/systemd/journald.conf.d
    printf '[Journal]\nSystemMaxUse=2G\n' > /etc/systemd/journald.conf.d/quant.conf
    systemctl restart systemd-journald

    step "核对"
    chronyc -n tracking | grep -E 'Leap status|System time'
    ufw status | grep -E '^(Status|[0-9]+/tcp)' || die "防火墙没有开"
    sshd -T | grep -qx 'passwordauthentication no' || echo "提醒：SSH 还能用密码登录。确认密钥能登录以后把它关掉"
    echo "从外面连得到的端口应该只有 SSH："
    ss -Hltn | awk '$4 !~ /^(127\.|\[::1\])/ {print "  监听 " $4}'
    echo "准备好了。下一步：放配置和凭证，见 docs/notes/trade-host.md"
}

# 整个写成函数、标准输入换成空的：脚本是从标准输入读进来的，中间哪个命令去读它，后半截就被吃掉了
main </dev/null
