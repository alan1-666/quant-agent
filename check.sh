#!/bin/bash
# 提交前在本机跑一遍和 CI 相同的检查。用法：./check.sh [quick]（quick 跳过两套检测构建）
set -euo pipefail
cd "$(dirname "$0")"
echo "== Python"
uv run ruff check -q .
uv run ruff format --check -q .
uv run pytest -q | tail -1
echo "== C++ 格式"; git ls-files -c -o --exclude-standard '*.cpp' '*.hpp' | xargs uv run clang-format --dry-run --Werror
presets="release asan tsan"
[ "${1:-}" = quick ] && presets="release"
for preset in $presets; do
    echo "== C++ $preset"
    cmake --preset "$preset" >/dev/null
    cmake --build --preset "$preset" | tail -1
    ctest --preset "$preset" | grep "tests passed"
done
echo "== Rust"
cargo fmt --all --check
cargo clippy --workspace -q -- -D warnings
cargo test --workspace -q 2>&1 | grep "test result" | head -2
scripts/build_strategy.sh
echo "== Agent"
# 内核是打过补丁的本地包，装过官方版的机器也要重装；测试要连数据库，先设好 QUANT_DATABASE_URL
(cd agent && npm ci --silent --ignore-scripts)
(cd agent && npm test --silent 2>&1 | grep -E "^ℹ (pass|fail|skipped)")
echo "全部通过"
