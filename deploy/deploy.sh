#!/bin/bash
# 把当前提交部署到研究机。用法：deploy/deploy.sh <ssh 别名>
# 机器上需要：用户 quant、目录 /opt/quant、Postgres 里的 quant 库（见 docs/notes/research-host.md）
set -euo pipefail
host=${1:?用法：deploy/deploy.sh <ssh 别名>}
cd "$(git rev-parse --show-toplevel)"
test -z "$(git status --porcelain)" || { echo "有未提交的改动，先提交"; exit 1; }
uv export --no-dev --no-hashes --format requirements-txt -q > /tmp/quant-requirements.txt
ssh "$host" 'rm -rf /opt/quant/app.new && install -d -o quant -g quant /opt/quant/app.new'
git archive HEAD research deploy | ssh "$host" 'tar -x -C /opt/quant/app.new && chown -R quant:quant /opt/quant/app.new'
scp -q /tmp/quant-requirements.txt "$host":/opt/quant/requirements.txt
ssh "$host" '
  set -e
  sudo -u quant /opt/quant/venv/bin/pip install -q -r /opt/quant/requirements.txt
  rm -rf /opt/quant/app.old; [ -d /opt/quant/app ] && mv /opt/quant/app /opt/quant/app.old; mv /opt/quant/app.new /opt/quant/app
  cp /opt/quant/app/deploy/quant-*.service /opt/quant/app/deploy/quant-*.timer /etc/systemd/system/
  systemctl daemon-reload
  systemctl enable -q quant-poly-markets.timer quant-poly-feed.service
  systemctl restart quant-poly-markets.timer
  systemctl is-active -q quant-poly-feed && systemctl restart quant-poly-feed || true
'
echo "已部署 $(git rev-parse --short HEAD)"
