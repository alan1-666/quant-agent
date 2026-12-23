import os
import shutil
import uuid
from pathlib import Path

import psycopg
import pytest

from research.registry import build, store

pytestmark = pytest.mark.skipif(
    "QUANT_DATABASE_URL" not in os.environ, reason="需要 Postgres：设置 QUANT_DATABASE_URL"
)

SEED = (Path(__file__).parents[2] / "strategies/seed/src/lib.rs").read_text()
WASM = b"\0asm fake"


@pytest.fixture
def conn():
    c = store.connect()
    schema = f"test_{uuid.uuid4().hex[:12]}"
    c.execute(f"create schema {schema}")
    c.execute(f"set search_path to {schema}")
    store.init_schema(c)
    yield c
    c.execute(f"drop schema {schema} cascade")
    c.close()


class FakeBuild:
    def __init__(self, result):
        self.result, self.calls = result, 0

    def __call__(self, source):
        self.calls += 1
        return self.result


def test_same_source_twice_is_one_record_and_one_build(conn):
    fake = FakeBuild(build.Result(wasm=WASM))
    a = store.submit(conn, "fn a() {}", {"model": "m"}, build=fake)
    b = store.submit(conn, "fn a() {}", build=fake)
    assert a == b and fake.calls == 1
    assert a["status"] == "built" and a["stage"] == "CANDIDATE" and a["origin"] == {"model": "m"}
    assert a["wasm_sha256"] == store._sha(WASM) and store.wasm(conn, a["id"]) == WASM
    assert conn.execute("select count(*) as n from candidate").fetchone()["n"] == 1
    assert store.get(conn, a["id"])["source"] == "fn a() {}"


def test_source_check_rejection_is_stored_and_never_reaches_the_compiler(conn):
    fake = FakeBuild(build.Result(wasm=WASM))
    row = store.submit(conn, 'const K: &str = include_str!("/home/quant/.env");', build=fake)
    assert fake.calls == 0
    assert row["status"] == "rejected" and row["reject_kind"] == "source_check"
    assert "include_str" in row["reject_detail"] and row["stage"] is None
    assert store.wasm(conn, row["id"]) is None


def test_compile_rejection_is_stored_and_not_rebuilt(conn):
    fake = FakeBuild(build.Result(reject_kind="compile", detail="error[E0308]"))
    a = store.submit(conn, "fn a() {}", build=fake)
    b = store.submit(conn, "fn a() {}", build=fake)
    assert a == b and fake.calls == 1 and a["reject_detail"] == "error[E0308]"


def test_environment_failure_stores_nothing(conn):
    def broken(source):
        raise RuntimeError("cargo 不见了")

    with pytest.raises(RuntimeError):
        store.submit(conn, "fn a() {}", build=broken)
    assert store.list_candidates(conn) == []


def test_list_is_newest_first(conn):
    fake = FakeBuild(build.Result(wasm=WASM))
    ids = [store.submit(conn, f"fn f{i}() {{}}", build=fake)["id"] for i in range(3)]
    assert [r["id"] for r in store.list_candidates(conn, limit=2)] == ids[:0:-1]


def test_a_changed_toolchain_builds_the_same_source_again(conn, monkeypatch):
    fake = FakeBuild(build.Result(wasm=WASM))
    a = store.submit(conn, "fn a() {}", build=fake)
    monkeypatch.setattr(build, "fingerprint", lambda: "改过策略工具包")
    b = store.submit(conn, "fn a() {}", build=fake)
    assert a["id"] != b["id"] and fake.calls == 2


def test_backtest_is_deduplicated_by_candidate_params_and_env(conn):
    cand = store.submit(conn, "fn a() {}", build=FakeBuild(build.Result(wasm=WASM)))["id"]
    a = store.enqueue_backtest(
        conn, cand, {"from": "2024-01", "to": "2025-12", "capital": 10000}, "env"
    )
    b = store.enqueue_backtest(
        conn, cand, {"capital": 10000, "to": "2025-12", "from": "2024-01"}, "env"
    )
    c = store.enqueue_backtest(
        conn, cand, {"from": "2024-01", "to": "2025-06", "capital": 10000}, "env"
    )
    d = store.enqueue_backtest(
        conn, cand, {"from": "2024-01", "to": "2025-12", "capital": 10000}, "新的引擎"
    )
    assert d["id"] not in (a["id"], c["id"])
    assert a["id"] == b["id"] != c["id"] and a["status"] == "queued"
    store.finish_backtest(conn, a["id"], result={"sharpe": 0.35})
    store.finish_backtest(conn, c["id"], error="exit 3")
    done, failed = store.get_backtest(conn, a["id"]), store.get_backtest(conn, c["id"])
    assert (done["status"], done["result"]) == ("done", {"sharpe": 0.35}) and done["finished"]
    assert (failed["status"], failed["error"]) == ("failed", "exit 3")


def test_backtest_needs_a_built_candidate(conn):
    rejected = store.submit(conn, "mod x;", build=FakeBuild(None))["id"]
    for cid in (rejected, 10**9):
        with pytest.raises(ValueError):
            store.enqueue_backtest(conn, cid, {}, "env")


def test_schema_refuses_a_built_candidate_without_a_module(conn):
    with pytest.raises(psycopg.errors.CheckViolation):
        conn.execute(
            "insert into candidate (source_sha256, toolchain_sha256, source, status, stage, build_ms) values ('x', 'y', '', 'built', 'CANDIDATE', 0)"
        )


@pytest.mark.skipif(shutil.which("cargo") is None, reason="需要 Rust 工具链")
def test_real_seed_end_to_end(conn):
    row = store.submit(conn, SEED)
    assert row["status"] == "built", row["reject_detail"]
    assert store.wasm(conn, row["id"])[:4] == b"\0asm" and row["build_ms"] > 0
