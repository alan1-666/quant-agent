#!/bin/bash
# 提交前在本机跑一遍和 CI 相同的检查。用法：./check.sh [quick]（quick 跳过两套检测构建）
# systemd-analyze、shellcheck、promtool 本机没装的，对应的检查会跳过，只有 CI 上才跑
set -euo pipefail
cd "$(dirname "$0")"

# 缺东西先说清楚。不查的话，要等 C++ 编完才在最后一步失败
need() { echo "跑不了：$*" >&2; exit 1; }
for tool in uv cmake ninja cargo node npm; do
    command -v "$tool" >/dev/null || need "没有装 $tool"
done
major=$(node -p 'process.versions.node.split(".")[0]')
[ "$major" -ge 24 ] || need "要 Node 24 以上，现在是 $major"
[ "$(uname)" != Darwin ] || [ -d /opt/homebrew/opt/openssl@3 ] || need "没有 OpenSSL 3：brew install openssl@3"
[ -n "${QUANT_DATABASE_URL:-}" ] || need "没有设置 QUANT_DATABASE_URL：登记库和 Agent 的测试要连一个 Postgres 17，每条测试建自己的临时库，用完就删"

# 平时只留一行。失败了把全部输出打出来，不然看不到原因
quiet() {
    local out
    out=$("$@" 2>&1) || { echo "$out" >&2; return 1; }
    echo "$out"
}
cpp() {
    echo "== C++ $1"
    quiet cmake --preset "$1" >/dev/null
    quiet cmake --build --preset "$1" | tail -1
    quiet ctest --preset "$1" | grep "tests passed"
}

echo "== 依赖"
cargo fetch -q --locked --target wasm32-unknown-unknown # 编候选策略是离线的，要先取下来
(cd agent && npm ci --silent --ignore-scripts)          # 内核是打过补丁的本地包，装过官方版的机器也要重装
echo "== 格式"
uv run ruff check -q .
uv run ruff format --check -q .
git ls-files -c -o --exclude-standard '*.cpp' '*.hpp' | xargs uv run clang-format --dry-run --Werror
cargo fmt --all --check
# Python 的端到端测试用的就是 build/release 里的程序和编好的策略，所以先编。反过来的话，测的是上一次编的
cpp release
scripts/build_strategy.sh
echo "== Python"
uv run --group evolve pytest -q -rs # 跳过了哪些、为什么，要看得见
[ "${1:-}" = quick ] || for preset in asan tsan; do cpp "$preset"; done
echo "== Rust"
cargo clippy --workspace -q -- -D warnings
quiet cargo test --workspace -q | grep "test result" | head -2
echo "== Agent"
(cd agent && quiet npm test --silent) | grep -E "^ℹ (pass|fail|skipped)"
echo "全部通过"
