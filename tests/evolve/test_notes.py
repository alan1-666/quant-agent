import json
import os
from decimal import Decimal

import pytest

from research.evolve.notes import MAX_PAID, PROMPT, write_notes
from research.evolve.proxy import Meter, Price
from research.registry import build, store
from tests.evolve.conftest import KEY, ok

MODEL = {"name": "m", "max_tokens": 800}


@pytest.fixture
def conn(db):
    with store.connect(db) as c:
        yield c


@pytest.fixture
def meter(db, model):
    return Meter(db, model.url, KEY, {"m": Price(Decimal(1), Decimal(2))}, "note")


def candidate(conn, source: str, stage: str) -> int:
    i = store.submit(conn, source, build=lambda s: build.Result(wasm=b"x" + s.encode()))["id"]
    conn.execute("update candidate set stage = %s where id = %s", (stage, i))
    details = {1: {"sharpe": 1.23}, 2: {"double_cost_return": 0.45}, 3: {"lockbox": {"sharpe": 7.654321}}, 4: {"correlations": {}}}  # fmt: skip
    for gate, d in details.items():
        conn.execute("insert into gate_result (candidate_id, gate, env_sha256, passed, detail) values (%s, %s, 'e', true, %s)",
                     (i, gate, json.dumps(d)))  # fmt: skip
    conn.execute("insert into lockbox_opening (source_sha256, candidate_id, result) values (%s, %s, %s)",
                 (source, i, json.dumps({"sharpe": 7.654321})))  # fmt: skip
    return i


def notes(conn) -> dict[int, str]:
    return {r["candidate_id"]: r["text"] for r in conn.execute("select * from strategy_note").fetchall()}  # fmt: skip


def test_each_selected_candidate_gets_one_note_without_the_lockbox(conn, model, meter):
    a, _, b = (candidate(conn, f"fn s{i}() {{}}", stage) for i, stage in enumerate(["DEDUP", "LOCKBOX", "PAPER"]))  # fmt: skip
    model.answer = lambda n, req: ok(f"第 {n} 页", 300, 40)
    assert len(write_notes(conn, meter, MODEL)) == 2 and write_notes(conn, meter, MODEL) == []
    assert notes(conn) == {a: "第 1 页", b: "第 2 页"} and len(model.requests) == 2
    sent = json.dumps(model.requests, ensure_ascii=False)
    assert "fn s0()" in sent and "1.23" in sent and "0.45" in sent
    assert (
        "7.654321" not in sent
        and "锁箱" not in sent
        and "门 3" not in sent
        and "lockbox" not in sent
    )
    paid = conn.execute("select source, run_id, prompt_tokens, output_tokens from llm_usage order by run_id").fetchall()  # fmt: skip
    assert [tuple(p.values()) for p in paid] == [
        ("note", f"candidate-{i}", 300, 40) for i in (a, b)
    ]


def test_over_budget_it_leaves_and_tries_next_time(conn, model, meter):
    a = candidate(conn, "fn a() {}", "DEDUP")
    conn.execute("update llm_budget set daily_usd = 0")
    assert "下次再写" in write_notes(conn, meter, MODEL)[0]
    assert model.requests == [] and notes(conn) == {}
    conn.execute("update llm_budget set daily_usd = 1")
    write_notes(conn, meter, MODEL)
    assert list(notes(conn)) == [a]


def test_an_empty_answer_is_not_saved_and_a_cut_one_says_so(conn, model, meter):
    a, b = candidate(conn, "fn a() {}", "DEDUP"), candidate(conn, "fn b() {}", "DEDUP")
    model.answer = lambda n, req: ok("") if n == 1 else ok("写到一半", finish_reason="length")
    assert "没写成" in write_notes(conn, meter, MODEL)[0]
    assert a not in notes(conn) and notes(conn)[b].endswith("被截断，后面没有了）")


def paid(conn) -> int:
    return conn.execute("select count(*) as n from llm_usage").fetchone()["n"]


@pytest.mark.parametrize("message", [{"content": ""}, {"content": None}, {}])
def test_a_candidate_that_never_gets_a_note_stops_costing_money(conn, model, meter, message):
    a, b = candidate(conn, "fn a() {}", "DEDUP"), candidate(conn, "fn b() {}", "DEDUP")
    model.answer = lambda n, req: ok("", message=message) if "fn a()" in str(req) else ok("好")
    said = [write_notes(conn, meter, MODEL) for _ in range(MAX_PAID + 2)]
    assert said[MAX_PAID:] == [[], []] and "不再试了" in said[MAX_PAID - 1][0]
    assert paid(conn) == MAX_PAID + 1 and notes(conn)[b] == "好"  # 没有连累后面的
    assert notes(conn)[a].startswith("没写成：付了 3 次") and "HTTP 200" in notes(conn)[a]
    # 改好配置、删掉那一行，就再试
    conn.execute("delete from strategy_note where candidate_id = %s", (a,))
    model.answer = lambda n, req: ok("这回写出来了")
    write_notes(conn, meter, MODEL)
    assert notes(conn)[a] == "这回写出来了"


def test_an_answer_eaten_by_thinking_says_what_to_change(conn, model, meter):
    candidate(conn, "fn a() {}", "DEDUP")
    model.answer = lambda n, req: ok("", finish_reason="length")
    assert "max_tokens" in write_notes(conn, meter, MODEL)[0]


def test_a_reply_without_an_answer_does_not_block_the_others(conn, model, meter):
    _, b = candidate(conn, "fn a() {}", "DEDUP"), candidate(conn, "fn b() {}", "DEDUP")
    model.answer = lambda n, req: (200, {}, {"choices": [], "usage": {"prompt_tokens": 1, "completion_tokens": 1}}) if n == 1 else ok("好")  # fmt: skip
    assert len(write_notes(conn, meter, MODEL)) == 2 and notes(conn) == {b: "好"}


def test_a_candidate_that_always_times_out_does_not_block_the_others_forever(conn, model, meter):
    """等回复超时的可能已经扣了钱，也算一次。算满就放手，轮到后面的。"""
    a, b = candidate(conn, "fn a() {}", "DEDUP"), candidate(conn, "fn b() {}", "DEDUP")
    model.answer = lambda n, req: (504, {}, {}) if "fn a()" in str(req) else ok("好")
    for _ in range(MAX_PAID + 1):
        write_notes(conn, meter, MODEL)
    assert paid(conn) == MAX_PAID + 1
    assert notes(conn)[a].startswith("没写成") and notes(conn)[b] == "好"


def test_two_writers_do_not_pay_twice(conn, db, model, meter):
    candidate(conn, "fn a() {}", "DEDUP")
    with store.connect(db) as other:
        other.execute("select pg_advisory_lock(hashtext('strategy_note'))")
        assert "另一个进程" in write_notes(conn, meter, MODEL)[0]
    assert model.requests == []


def test_the_prompt_does_not_mention_the_lockbox():
    assert "锁箱" not in PROMPT


pytestmark = pytest.mark.skipif("QUANT_DATABASE_URL" not in os.environ, reason="需要 Postgres")
