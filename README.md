# web3-quant

AI 交易研究员：agent 负责发现机会、写策略、跑回测；通过晋级门并经人工批准的策略由 C++ 实盘链路执行。

- 架构：[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)
- 开发流程和进度：[docs/DEVELOPMENT.md](docs/DEVELOPMENT.md)

## 本地检查

```bash
uv sync
uv run ruff check . && uv run ruff format --check . && uv run pytest
```
