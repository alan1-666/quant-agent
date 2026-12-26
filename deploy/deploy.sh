#!/bin/bash
# 把当前提交部署到研究机。用法：deploy/deploy.sh <ssh 别名> [部件…]
#   不写部件   = collect
#   collect    代码和配置，加三个录制定时器：Hyperliquid 默认永续、股票区，和两家股票合约的盘口（顺带存交易时段）。
#              链上索引的单元只拷过去，不开
#   dashboard  放数据库的那台：Grafana 看板和告警、自检、数据库备份
#   agent      跑 agent 的那台：编译隔离、会话导出、预算叫醒、策略衰减检查
#   evolve     agent 那些，再加进化循环。会一直花模型的钱，要单独写出来才装
# 机器上需要：用户 quant、目录 /opt/quant、Postgres 里的 quant 库（见 docs/notes/research-host.md 和 research-ops.md）
set -euo pipefail
host=${1:?用法：deploy/deploy.sh <ssh 别名> [collect|dashboard|agent|evolve]…}
shift
[ $# -gt 0 ] || set -- collect
paths="research deploy config" group="" extra=""
for part in "$@"; do
    case $part in
        collect) ;;
        dashboard) extra="$extra $part" ;;
        # 这两项要编译策略和回测程序，除了文档和测试全都要
        agent | evolve) extra="$extra agent $part" paths=". :!docs :!tests" group="--group evolve" ;;
        *) echo "不认识的部件：$part"; exit 1 ;;
    esac
done
cd "$(git rev-parse --show-toplevel)"
test -z "$(git status --porcelain)" || { echo "有未提交的改动，先提交"; exit 1; }
case " $extra " in *" agent "*) ;; *)
    # 代码目录是整个换掉的，少拷了东西，正在跑的 agent 和进化循环就坏了
    ssh "$host" 'test ! -e /usr/local/sbin/quant-build' || { echo "这台机器装过 agent，部件里要写上 agent 或 evolve"; exit 1; } ;;
esac
uv export --no-dev $group --no-hashes --format requirements-txt -q > /tmp/quant-requirements.txt
# /opt/quant 这一层归 root，quant 只拥有里面的几个目录。不然 quant 把 runs 之类的名字换成软链接，
# 下面以 root 建目录、改属主、写文件，就都落到链接指的地方去了。先改属主再查，查完就换不了了
ssh "$host" '
  set -e
  chown root:quant /opt/quant
  chmod 750 /opt/quant
  links=$(find /opt/quant -maxdepth 1 -type l)
  [ -z "$links" ] || { echo "/opt/quant 下面不许有软链接（要放到别的盘就用 bind 挂载）：$links"; exit 1; }
'
# 先放进只有 root 能写的目录。装进系统的单元、脚本都从这里拿，不从 quant 能改的 /opt/quant/app 拿
ssh "$host" 'rm -rf /opt/quant-build/src.new && install -d -m 755 /opt/quant-build /opt/quant-build/src.new'
git archive HEAD $paths | ssh "$host" 'tar -x --no-same-permissions -C /opt/quant-build/src.new'
scp -q /tmp/quant-requirements.txt "$host":/opt/quant-build/requirements.txt
ssh "$host" '
  set -e
  rm -rf /opt/quant/app.new
  install -d -o quant -g quant /opt/quant/app.new
  sudo -u quant cp -r /opt/quant-build/src.new/. /opt/quant/app.new
  sudo -u quant /opt/quant/venv/bin/pip install -q -r /opt/quant-build/requirements.txt
  rm -rf /opt/quant-build/src; mv /opt/quant-build/src.new /opt/quant-build/src
  rm -rf /opt/quant/app.old; [ -d /opt/quant/app ] && mv /opt/quant/app /opt/quant/app.old; mv /opt/quant/app.new /opt/quant/app
  install -d -o quant -g quant /opt/quant/data
'
case " $* " in *" collect "*)
    ssh "$host" '
      set -e
      cp /opt/quant-build/src/deploy/quant-*.service /opt/quant-build/src/deploy/quant-*.timer /etc/systemd/system/
      systemctl daemon-reload
      systemctl enable -q --now quant-hl-record.timer quant-hl-record-xyz.timer quant-book-record.timer
    ' ;;
esac
[ -z "$extra" ] || ssh "$host" "/opt/quant-build/src/deploy/research/install.sh$extra"
echo "已部署 $(git rev-parse --short HEAD)：$*"
