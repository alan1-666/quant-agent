# web3-quant

AI 交易研究员：agent 负责发现机会、写策略、跑回测；通过晋级门并经人工批准的策略由 C++ 实盘链路执行。

- 架构：[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)
- 开发流程和进度：[docs/DEVELOPMENT.md](docs/DEVELOPMENT.md)

## 本地检查

需要 uv、CMake、Ninja、clang、Rust（版本见 `rust-toolchain.toml`）。

```bash
./check.sh
```

和 CI 跑的是同一套：Python 的 ruff 和 pytest；C++ 的格式检查，以及 release、asan、tsan 三种构建下的测试；Rust 的格式、clippy、测试和 wasm 编译。
