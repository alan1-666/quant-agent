#!/bin/sh
# 把策略编成 wasm 并检查。路径前缀统一改写，模块里不带本机目录，换台机器编出来也一样。
set -eu
cd "$(dirname "$0")/.."
RUSTFLAGS="--remap-path-prefix=$PWD=. --remap-path-prefix=${CARGO_HOME:-$HOME/.cargo}=cargo --remap-path-prefix=${RUSTUP_HOME:-$HOME/.rustup}=rustup" \
    cargo build -q --release --target wasm32-unknown-unknown -p strategy-module
out=target/wasm32-unknown-unknown/release/strategy_module.wasm
python3 scripts/check_wasm.py "$out"
if LC_ALL=C grep -a -q -e "$HOME" "$out"; then echo "模块里带着本机路径 $HOME"; exit 1; fi
