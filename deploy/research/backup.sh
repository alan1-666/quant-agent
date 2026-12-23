#!/bin/bash
# 把一个库备份到本机目录，只留最近 14 份。用法：backup.sh <目录> <库名>
# 恢复：pg_restore --no-owner -d <空库> <文件>
set -euo pipefail
dir=$1 db=$2 keep=14
out="$dir/$db-$(date -u +%Y%m%dT%H%M%SZ).dump"
rm -f "$dir"/*.part # 上次中途断掉的
pg_dump --format=custom --file="$out.part" "$db"
pg_restore --list "$out.part" >/dev/null # 读得出目录才算数，再改成正式的名字
mv "$out.part" "$out"
# 新的确实写好了，才删旧的。名字里是时间，按名字排就是按时间排
ls -1 "$dir/$db"-*.dump | sort -r | tail -n +$((keep + 1)) | while read -r old; do rm -f "$old"; done
echo "${out}，$(du -h "$out" | cut -f1)，共 $(ls -1 "$dir/$db"-*.dump | wc -l | tr -d ' ') 份"
