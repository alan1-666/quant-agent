"""测试用的 MCP 服务：几个行为可控的工具。调用记在 FAKE_MCP_DIR/calls.log，提交按内容去重存在 store.json。"""

import json
import os
import time
from pathlib import Path

from mcp.server.mcpserver import MCPServer
from mcp.server.mcpserver.exceptions import ToolError

DIR = Path(os.environ["FAKE_MCP_DIR"])
mcp = MCPServer("fake")


def log(line: str) -> None:
    with open(DIR / "calls.log", "a") as f:
        f.write(line + "\n")


if "FAKE_KEY" in os.environ:
    log("拿到了模型的 Key")  # 工具服务不该看到它，测试里核对


@mcp.tool()
def submit_candidate(source: str) -> dict:
    """提交源码。同样的内容只存一条。"""
    log(f"submit_candidate start {source}")
    time.sleep(float(os.environ.get("FAKE_MCP_SLEEP", "0")))
    path = DIR / "store.json"
    store = json.loads(path.read_text()) if path.exists() else []
    if source not in store:
        store.append(source)
        path.write_text(json.dumps(store))
    log(f"submit_candidate done {source}")
    return {"id": store.index(source) + 1}


@mcp.tool()
def list_datasets() -> str:
    """有哪些数据。"""
    log("list_datasets")
    return "BTCUSDT 2024-01-01 到 2026-06-01"


@mcp.tool()
def get_job(job_id: int) -> str:
    """总是失败。"""
    log(f"get_job {job_id}")
    raise ToolError(f"没有任务 {job_id}")


@mcp.tool()
def place_order(symbol: str) -> str:
    """不在任何技能的白名单里。"""
    log(f"place_order {symbol}")
    return "下单了"


mcp.run()
