"""策略登记库的读写。连接串来自环境变量 QUANT_DATABASE_URL。"""

import hashlib
import json
import os
import time
from pathlib import Path

import psycopg
from psycopg.rows import dict_row
from psycopg.types.json import Jsonb

from research.registry import build as builder
from research.registry import srccheck

SUMMARY = "id, source_sha256, status, reject_kind, reject_detail, wasm_sha256, stage, origin, build_ms, created"
BACKTEST = "id, candidate_id, params, env_sha256, status, result, error, created, finished"


def connect(url: str | None = None) -> psycopg.Connection:
    return psycopg.connect(
        url or os.environ["QUANT_DATABASE_URL"], autocommit=True, row_factory=dict_row
    )


def init_schema(conn: psycopg.Connection) -> None:
    conn.execute(Path(__file__).with_name("schema.sql").read_text())


def _sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def submit(conn, source: str, origin: dict | None = None, *, build=builder.build) -> dict:
    """检查、编译、入库，返回候选的摘要。同样的源码再提交，直接返回原来那条，不重新编译；
    编译环境变过（比如改了策略工具包）就重新编译，另存一条。"""
    sha, toolchain = _sha(source.encode()), builder.fingerprint()
    find = f"select {SUMMARY} from candidate where source_sha256 = %s and toolchain_sha256 = %s"
    if row := conn.execute(find, (sha, toolchain)).fetchone():
        return row
    started = time.monotonic()
    problems = srccheck.check(source)
    res = builder.Result(reject_kind="source_check", detail="\n".join(problems)) if problems else build(source)  # fmt: skip
    built = res.wasm is not None
    conn.execute(
        "insert into candidate (source_sha256, toolchain_sha256, source, status, reject_kind, reject_detail, wasm, wasm_sha256, stage, origin, build_ms) "
        "values (%s, %s, %s, %s, %s, %s, %s, %s, %s, %s, %s) on conflict (source_sha256, toolchain_sha256) do nothing",
        (sha, toolchain, source, "built" if built else "rejected", res.reject_kind, res.detail, res.wasm,
         _sha(res.wasm) if built else None, "CANDIDATE" if built else None, Jsonb(origin or {}),
         int((time.monotonic() - started) * 1000)),
    )  # fmt: skip
    return conn.execute(find, (sha, toolchain)).fetchone()


def get(conn, candidate_id: int) -> dict | None:
    """摘要加源码。"""
    return conn.execute(f"select {SUMMARY}, source from candidate where id = %s", (candidate_id,)).fetchone()  # fmt: skip


def wasm(conn, candidate_id: int) -> bytes | None:
    row = conn.execute("select wasm from candidate where id = %s", (candidate_id,)).fetchone()
    return row and row["wasm"]


def list_candidates(conn, limit: int = 50) -> list[dict]:
    return conn.execute(f"select {SUMMARY} from candidate order by id desc limit %s", (limit,)).fetchall()  # fmt: skip


def enqueue_backtest(conn, candidate_id: int, params: dict, env: str) -> dict:
    """登记一次回测。同一个候选、同样的参数、同样的引擎和数据只有一条，重复调用返回原来那条。
    env 是引擎和数据的指纹。"""
    cand = conn.execute("select status from candidate where id = %s", (candidate_id,)).fetchone()
    if cand is None or cand["status"] != "built":
        raise ValueError(f"候选 {candidate_id} 不存在或没有编译通过")
    sha = _sha(json.dumps(params, sort_keys=True, separators=(",", ":")).encode())
    conn.execute(
        "insert into backtest (candidate_id, params, params_sha256, env_sha256) values (%s, %s, %s, %s) "
        "on conflict (candidate_id, params_sha256, env_sha256) do nothing",
        (candidate_id, Jsonb(params), sha, env),
    )
    return conn.execute(
        f"select {BACKTEST} from backtest where candidate_id = %s and params_sha256 = %s and env_sha256 = %s",
        (candidate_id, sha, env),
    ).fetchone()  # fmt: skip


def finish_backtest(conn, backtest_id: int, *, result: dict | None = None, error: str | None = None) -> None:  # fmt: skip
    assert (result is None) != (error is None), "result 和 error 给且只给一个"
    conn.execute(
        "update backtest set status = %s, result = %s, error = %s, finished = now() where id = %s",
        ("done" if error is None else "failed", Jsonb(result) if result is not None else None, error, backtest_id),
    )  # fmt: skip


def get_backtest(conn, backtest_id: int) -> dict | None:
    return conn.execute(f"select {BACKTEST} from backtest where id = %s", (backtest_id,)).fetchone()


def list_backtests(conn, candidate_id: int) -> list[dict]:
    return conn.execute(
        f"select {BACKTEST} from backtest where candidate_id = %s order by id", (candidate_id,)
    ).fetchall()


def propose(conn, candidate_id: int, rationale: str) -> dict:
    """登记一条提案。一个候选只有一条，再提交返回原来那条（理由不覆盖）。"""
    conn.execute(
        "insert into proposal (candidate_id, rationale) values (%s, %s) on conflict (candidate_id) do nothing",
        (candidate_id, rationale),
    )
    return conn.execute(
        "select id, candidate_id, rationale, created from proposal where candidate_id = %s",
        (candidate_id,),
    ).fetchone()
