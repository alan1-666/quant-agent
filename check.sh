#!/bin/bash
# 提交前在本机跑一遍和 CI 相同的检查。用法：./check.sh [quick]（quick 跳过两套检测构建）
set -euo pipefail
cd "$(dirname "$0")"
echo "== Python"; uv run ruff check . && uv run ruff format --check -q . && uv run pytest -q | tail -1
echo "== C++ 格式"; git ls-files -c -o --exclude-standard '*.cpp' '*.hpp' | xargs uv run clang-format --dry-run --Werror
presets="release asan tsan"
[ "${1:-}" = quick ] && presets="release"
for preset in $presets; do
    echo "== C++ $preset"
    cmake --preset "$preset" >/dev/null && cmake --build --preset "$preset" | tail -1 && ctest --preset "$preset" | grep "tests passed"
done
echo "== Rust"; cargo fmt --all --check && cargo clippy --workspace -q -- -D warnings && cargo test --workspace -q 2>&1 | grep "test result" | head -1
cargo build -q --release --target wasm32-unknown-unknown --workspace
echo "全部通过"
