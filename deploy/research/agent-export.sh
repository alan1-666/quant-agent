#!/bin/bash
# 把有变化的 agent 会话逐个导入 Postgres。由 quant-agent-export.service 每小时执行，工作目录是 /opt/quant/app。
# 导过之后没再变的跳过：每导一个都要拉起一次 MCP 服务。一个失败不耽误别的，最后以失败退出。
set -uo pipefail
shopt -s nullglob
failed=0
for meta in runs/agent/*.json; do
    id=$(basename "$meta" .json)
    db=runs/agent/$id.sqlite
    mark=runs/agent/$id.exported
    [ -e "$db" ] || continue # 刚建，还没有内容
    if [ -e "$mark" ] && ! [ "$db" -nt "$mark" ] && ! [ "$db-wal" -nt "$mark" ]; then continue; fi
    if node agent/src/cli.ts export "$id"; then touch "$mark"; else echo "$id 没导进去" >&2; failed=1; fi
done
exit $failed
