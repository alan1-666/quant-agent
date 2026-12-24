#!/bin/bash
# 在研究机上装选装的部件，由 deploy/deploy.sh 以 root 调用。用法：install.sh <dashboard|agent|evolve>…
# 可以反复执行。缺软件、缺密钥就停下来说清楚缺什么，不替人造。
set -euo pipefail
src=/opt/quant-build/src
here=$src/deploy/research

die() { echo "没装：$*" >&2; exit 1; }
need() { for c in "$@"; do command -v "$c" >/dev/null || die "机器上没有 ${c}，先装上（docs/notes/research-ops.md）"; done; }
secret() {
    [ -f "$1" ] || die "没有 $1。照 deploy/research/$(basename "$1").example 建一份"
    [ "$(stat -c '%U %a' "$1")" = "root 600" ] || die "$1 要属主 root、权限 600"
    ! grep -q '^[^#]*=.*<' "$1" || die "$1 里还有没填的 <…>"
}
units() {
    for u in "$@"; do install -m 644 "$here/systemd/$u" /etc/systemd/system/; done
    systemctl daemon-reload
}

# 放采集和数据库的那台：看板、告警、自检、备份
dashboard() {
    need grafana-server pg_dump psql
    secret /etc/quant/grafana.env
    # 只读角色，按系统用户认证，没有密码；能看的视图在 views.sql 里逐个点名
    sudo -u postgres psql -qtAc "select 1 from pg_roles where rolname = 'grafana'" | grep -q 1 ||
        sudo -u postgres psql -qc 'create role grafana login'
    (cd /opt/quant/app && sudo -u quant env QUANT_DATABASE_URL=postgresql:///quant /opt/quant/venv/bin/python -m research.ops init)
    rm -rf /etc/grafana/quant
    cp -r "$here/grafana" /etc/grafana/quant
    chown -R root:grafana /etc/grafana/quant
    chmod -R u=rwX,g=rX,o= /etc/grafana/quant
    install -D -m 644 "$here/systemd/grafana-server.conf" /etc/systemd/system/grafana-server.service.d/quant.conf
    install -d -o quant -g quant -m 700 /opt/quant/backup
    units quant-check@.service quant-check@.timer quant-backup.service quant-backup.timer
    systemctl enable -q --now quant-check@data.timer quant-backup.timer
    systemctl enable -q grafana-server
    systemctl restart grafana-server
}

# 跑 agent 和编译的那台
agent() {
    need node npm cmake ninja clang++ cc rustup cargo flock visudo ssh python3
    # 回测程序要 OpenSSL 3 的头文件。缺的是文件不是命令，上面那行查不出来
    [ -f /usr/include/openssl/ssl.h ] || die "没有 /usr/include/openssl/ssl.h：apt install libssl-dev"
    [ "$(node -p 'process.versions.node.split(".")[0]')" -ge 24 ] || die "Node 要 24 以上"
    secret /etc/quant/research.env
    [ -f /etc/quant/model.json ] || die "没有 /etc/quant/model.json。照 model.json.example 建一份"
    ! grep -q '<' /etc/quant/model.json || die "/etc/quant/model.json 里还有没填的 <…>"
    [ -f /etc/quant/db_tunnel.conf ] || die "没有 /etc/quant/db_tunnel.conf。照 db_tunnel.conf.example 建一份"
    [ -d /opt/quant/data/col ] || die "/opt/quant/data 里没有行情，先同步过来"

    # 运行时写的东西放在代码目录外面，重新部署不会丢。程序按仓库里的相对路径找，所以做成链接
    install -d -o quant -g quant /opt/quant/runs /opt/quant/build /opt/quant/target
    for d in runs data build target; do sudo -u quant ln -sfn "/opt/quant/$d" "/opt/quant/app/$d"; done
    # quant 的家目录就是 /opt/quant，归 root，npm 的缓存要另外指个地方
    (cd /opt/quant/app/agent && sudo -u quant -H npm ci --silent --omit=dev --cache /opt/quant/build/npm)
    (cd /opt/quant/app && sudo -u quant -H env CXX=clang++ cmake --preset release -DQUANT_BENCH=OFF >/dev/null &&
        sudo -u quant -H cmake --build --preset release --target backtest)

    # 编译隔离：单独的用户；工具链和离线依赖归 root，编译用户只能读
    id quant-build >/dev/null 2>&1 || useradd --system --no-create-home --shell /usr/sbin/nologin quant-build
    export RUSTUP_HOME=/opt/quant-build/rustup CARGO_HOME=/opt/quant-build/cargo
    rustup toolchain install "$(sed -n 's/^channel = "\(.*\)"/\1/p' "$src/rust-toolchain.toml")" \
        --profile minimal -c rustfmt -c clippy -t wasm32-unknown-unknown
    (cd "$src" && cargo fetch --locked --target wasm32-unknown-unknown)
    chmod -R a+rX /opt/quant-build
    install -m 755 "$here/quant-build" /usr/local/sbin/quant-build
    install -m 755 "$here/quant-agent" /usr/local/bin/quant-agent
    visudo -qcf "$here/quant-build.sudoers"
    install -m 440 "$here/quant-build.sudoers" /etc/sudoers.d/quant-build
    # 隔离没拦住就到此为止：后面的服务一个都不启动。先收回 sudo，这样不管谁来调都编不了；
    # 以前装的、会编译策略的服务停掉并取消开机自启，不然重启一次又跑起来了
    python3 "$here/sandbox_check.py" || {
        rm -f /etc/sudoers.d/quant-build
        # 一个一个来：有一个没装过，systemctl disable 会整条命令都不做
        for u in quant-evolve.service quant-{agent-wake,decay}.{timer,service}; do
            systemctl cat "$u" >/dev/null 2>&1 || continue
            systemctl disable -q --now "$u" || echo "$u 没停掉，要手工停" >&2
        done
        die "编译隔离的自检没过，看上面哪一项。会编译策略的服务都停用了，修好后重新部署；原来开着进化循环的，部件要写 evolve"
    }

    units quant-db-tunnel.service quant-check@.service quant-check@.timer quant-agent-export.service quant-agent-export.timer \
        quant-agent-wake.service quant-agent-wake.timer quant-decay.service quant-decay.timer
    systemctl enable -q --now quant-db-tunnel.service
    systemctl enable -q --now quant-check@agent.timer quant-agent-export.timer quant-agent-wake.timer quant-decay.timer
    systemctl try-restart quant-evolve.service 2>/dev/null || true # 没装过进化循环时没有这个单元
}

# 进化循环会一直花钱，所以单独一项，不跟着 agent 自动开
evolve() {
    [ -x /usr/local/sbin/quant-build ] || die "进化循环要先装 agent 这一项"
    units quant-evolve.service
    systemctl reset-failed quant-evolve.service 2>/dev/null || true
    systemctl enable -q quant-evolve.service
    systemctl restart quant-evolve.service
}

for part in dashboard agent evolve; do # 按依赖的先后装，不管命令行里怎么写
    for want in "$@"; do
        [ "$want" = "$part" ] || continue
        "$part"
        echo "已装 $part"
        break
    done
done
