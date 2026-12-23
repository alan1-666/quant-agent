import os
import uuid
from pathlib import Path

import pytest

from research.registry import build, store

LIVE_SCHEMA = Path(__file__).parents[2] / "research/live/schema.sql"


@pytest.fixture
def conn():
    """一个临时 schema，登记库和实盘结果的表都建好。"""
    if "QUANT_DATABASE_URL" not in os.environ:
        pytest.skip("需要 Postgres：设置 QUANT_DATABASE_URL")
    c = store.connect()
    schema = f"test_{uuid.uuid4().hex[:12]}"
    c.execute(f"create schema {schema}")
    c.execute(f"set search_path to {schema}")
    store.init_schema(c)
    c.execute(LIVE_SCHEMA.read_text())
    yield c
    c.execute(f"drop schema {schema} cascade")
    c.close()


@pytest.fixture
def paper(conn):
    """造一个已经在模拟盘的候选。返回候选编号。"""

    def make(name: str = "a", account: int = 101) -> int:
        cid = store.submit(
            conn, f"fn {name}() {{}}", build=lambda s: build.Result(wasm=b"\0asm" + s.encode())
        )["id"]
        store.set_stage(conn, cid, "DEDUP", who="gates", why="过了 4 道门")
        store.start_paper(
            conn, cid, account_id=account, capital=10_000 * 10**8, leverage_bp=10_000, instruments=[1]
        )  # fmt: skip
        return cid

    return make
