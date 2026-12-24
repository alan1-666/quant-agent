#!/bin/bash
# 把当前提交部署到交易机。在自己电脑上跑，SSH 别名要能以 root 登录：
#     deploy/trader/deploy.sh <ssh 别名>              部署
#     deploy/trader/deploy.sh <ssh 别名> --rollback   退回上一版
#
# 程序用 CI 编好的那份，不在交易机上编：跑的就是测过的那一份，交易机上也不用装编译器和源码。
# 找的是 main 分支上通过的 cpp 流水线，而且从那次到现在 C++ 一行没变过。需要本机装好 gh 并登录。
# 产物 90 天过期。C++ 一直没改、过期了的话，手动跑一次：gh workflow run cpp.yml --ref main
#
# 换版本的顺序（真正动手的是交易机上的 activate.sh，部署和回滚走同一段）：
#   全部查完（凭证、配置、--check）才动 → 切链接 → 先重启守护进程，等它查到全部账户 → 再重启 trader，等它接管完
# 中间哪一步不对，程序和 systemd 单元一起退回原来那版。
# 任何时候两个里至少有一个在看着账户。trader 停下时撤单、不平仓，起来后按交易所的实际持仓接管，
# 所以平时有持仓也直接部署。改了存盘格式或品种精度的版本，先 qctl.sh flatten，空仓以后再换。
set -euo pipefail
die() { echo "没有部署：$*" >&2; exit 1; }

[[ ${1:-} =~ ^[A-Za-z0-9_][A-Za-z0-9_.@-]*$ ]] || die "用法：deploy/trader/deploy.sh <ssh 别名> [--rollback]"
host=$1
activate() { # 远端的命令。换到一半断了线，交易机上会接着做完
    local code=0
    ssh -- "$host" "$1" || code=$?
    [ "$code" != 255 ] || echo "连接断了。要是已经开始换，它会自己做完：换好，或者退回去。重新连上看 /var/log/quant-activate.log" >&2
    exit "$code"
}
case ${2:-} in
    "") ;;
    --rollback)
        # 上一版自己带着激活脚本，还是同样的检查、同样的顺序
        activate 'test -L /opt/quant/previous || { echo "没有上一版" >&2; exit 1; }; exec "$(readlink -f /opt/quant/previous)/app/deploy/trader/activate.sh"'
        ;;
    *) die "不认识：$2" ;;
esac

cd "$(git rev-parse --show-toplevel)"
[ -z "$(git status --porcelain)" ] || die "有未提交的改动，先提交"
sha=$(git rev-parse HEAD)

if ! ssh -- "$host" "test -d /opt/quant/releases/$sha"; then # 已经传过的，直接激活
    tmp=$(mktemp -d)
    trap 'rm -rf "${tmp:?}"' EXIT
    # 只认 main 上推送的和手动跑的。不能省掉 --event：别人的仓库里也叫 main 的分支提了 PR，也会列在 main 下面，
    # 那里的产物不能拿来用。合起来编号大的在前，也就是新的在前，旧的多半过期了
    for event in push workflow_dispatch; do
        gh run list --workflow cpp.yml --branch main --event "$event" --status success --limit 50 \
            --json databaseId,headSha --jq '.[] | "\(.databaseId) \(.headSha)"'
    done | sort -rn >"$tmp/runs"
    run=""
    while read -r id built; do
        git cat-file -e "$built^{commit}" 2>/dev/null || continue
        if git diff --quiet "$built" HEAD -- libs apps CMakeLists.txt CMakePresets.json .github/workflows/cpp.yml; then
            run=$id
            break
        fi
    done <"$tmp/runs"
    [ -n "$run" ] || die "没有找到和当前 C++ 代码一样、而且通过了的流水线。先推到 main，等 cpp 跑完"

    mkdir -p "$tmp/release/bin" "$tmp/release/app"
    gh run download "$run" --name trade-binaries --dir "$tmp/release/bin" ||
        die "流水线 $run 的产物取不下来，多半是过了 90 天。先跑 gh workflow run cpp.yml --ref main，等它通过再来"
    for p in trader risk_guard; do
        [ -f "$tmp/release/bin/$p" ] || die "流水线 $run 的产物里没有 $p"
        chmod 755 "$tmp/release/bin/$p"
    done
    git archive HEAD research deploy | tar -x -C "$tmp/release/app"
    # 交易机上的 Python 只有拉策略和灌库两件事，只要数据库驱动。版本和哈希照 uv.lock
    uv export --no-dev --format requirements-txt -q |
        awk '/^[a-z]/ {keep = /^(psycopg|psycopg-binary|typing-extensions)[= ]/} keep' >"$tmp/release/requirements.txt"

    echo "== 上传 ${sha:0:12}（流水线 $run 编的）"
    # 先放进 .new 再改名：传到一半断了，不会留下一个看着完整的目录
    new=/opt/quant/releases/$sha.new
    COPYFILE_DISABLE=1 tar -c -C "$tmp/release" . | ssh -- "$host" "
        set -e
        rm -rf $new
        install -d -m 755 $new
        tar -x --no-same-owner --no-same-permissions -C $new
        python3 -m venv $new/venv
        $new/venv/bin/python -m pip install -q --require-hashes --only-binary :all: -r $new/requirements.txt
        mv $new /opt/quant/releases/$sha"
fi
activate "/opt/quant/releases/$sha/app/deploy/trader/activate.sh"
