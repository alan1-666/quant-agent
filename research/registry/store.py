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

GATE_STAGES = ("CANDIDATE", "ROBUST", "LOCKBOX", "DEDUP")
LIVE_STAGES = ("LIVE_SMALL", "LIVE")
# 阶段怎么流转只写在这里，不在表里的一律不许。
# 程序自己能做的：门 1 到 4 之间随结果来回走；过了门 4 进模拟盘；从实盘降回模拟盘。
AUTO = {(a, b) for a in GATE_STAGES for b in GATE_STAGES} | {
    ("DEDUP", "PAPER"), ("LIVE_SMALL", "PAPER"), ("LIVE", "PAPER"),
}  # fmt: skip
# 要人做的：进实盘（还必须带签名，走 record_approval）、彻底下线。
HUMAN = {("PAPER", "LIVE_SMALL"), ("LIVE_SMALL", "LIVE")} | {
    (s, "RETIRED") for s in (*GATE_STAGES, "PAPER", *LIVE_STAGES)
}

LOCK_ACCOUNTS = "lock table approval in share row exclusive mode"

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


def set_stage(conn, candidate_id: int, to: str, *, who: str, why: str) -> None:
    """程序自动改阶段。AUTO 里没有的（进实盘、下线）会拒绝。"""
    _move(conn, candidate_id, to, who, why, AUTO)


def retire(conn, candidate_id: int, *, who: str, why: str) -> None:
    """人决定彻底下线。模拟盘账户让出来。"""
    with conn.transaction():
        _move(conn, candidate_id, "RETIRED", who, why, HUMAN)
        conn.execute(
            "update deployment set paper_account_id = null where candidate_id = %s", (candidate_id,)
        )


def _move(conn, candidate_id: int, to: str, who: str, why: str, allowed: set) -> None:
    with conn.transaction():
        row = conn.execute("select stage from candidate where id = %s for update", (candidate_id,)).fetchone()  # fmt: skip
        if row is None or row["stage"] is None:
            raise ValueError(f"候选 {candidate_id} 不存在或没有编译通过")
        if row["stage"] == to:
            return
        if (row["stage"], to) not in allowed:
            raise ValueError(f"候选 {candidate_id} 不能从 {row['stage']} 变成 {to}")
        conn.execute("update candidate set stage = %s where id = %s", (to, candidate_id))
        conn.execute(
            "insert into stage_change (candidate_id, from_stage, to_stage, who, why) values (%s, %s, %s, %s, %s)",
            (candidate_id, row["stage"], to, who, why),
        )


def check_account(conn, account_id: int, candidate_id: int, *, live: bool) -> None:
    """一个编号在交易机上只能是模拟或实盘中的一种，也只能给一个策略。不行就抛 ValueError。

    写库的两处（start_paper、record_approval）都要在事务里先锁 approval 再调它：先查再插，不锁挡不住并发。
    进模拟盘时查的是「签过实盘批准没有」，不只是现在有没有人在用：实盘策略降级以后，交易机上那个编号仍然是实盘账户。
    """
    if not live:
        signed = "select from approval where (payload::jsonb->>'account_id')::int = %s limit 1"
        if conn.execute(signed, (account_id,)).fetchone() is not None:
            raise ValueError(f"账户 {account_id} 签过实盘批准，是实盘账户，模拟盘要用另一个编号")
        return  # 有没有别的策略在用，由 deployment 表的唯一约束管
    taken = conn.execute(
        "select c.id from candidate c join lateral (select payload::jsonb as p from approval "
        "where candidate_id = c.id and stage = c.stage order by id desc limit 1) a on true "
        "where c.id <> %s and c.stage = any(%s) and (a.p->>'account_id')::int = %s",
        (candidate_id, list(LIVE_STAGES), account_id),
    ).fetchone()
    if taken:
        raise ValueError(f"账户 {account_id} 正给候选 {taken['id']} 用，一个账户只能给一个策略")
    if conn.execute("select from deployment where paper_account_id = %s", (account_id,)).fetchone() is not None:  # fmt: skip
        raise ValueError(f"账户 {account_id} 是模拟账户，实盘要用另一个编号")


def start_paper(
    conn, candidate_id: int, *, account_id: int, capital: int, leverage_bp: int, instruments: list[int]
) -> int:  # fmt: skip
    """过了门 4 的候选进模拟盘，返回策略号。capital 的单位是 10^-8。"""
    try:
        with conn.transaction():
            conn.execute(LOCK_ACCOUNTS)
            check_account(conn, account_id, candidate_id, live=False)
            row = conn.execute(
                "insert into deployment (candidate_id, paper_account_id, capital, leverage_bp, instruments) "
                "values (%s, %s, %s, %s, %s) returning strategy_id",
                (candidate_id, account_id, capital, leverage_bp, Jsonb(instruments)),
            ).fetchone()
            set_stage(conn, candidate_id, "PAPER", who="start_paper", why=f"过了门 4，模拟盘账户 {account_id}")  # fmt: skip
    except psycopg.errors.UniqueViolation as e:
        raise ValueError(f"候选 {candidate_id} 已经部署过，或者账户 {account_id} 已被占用") from e
    return row["strategy_id"]


def entered_paper(conn, candidate_id: int) -> int:
    """最近一次进模拟盘的时间，UTC 纳秒。没进过是 0。门 5 只认这以后的数据，批准时也按它核对。"""
    return conn.execute(
        "select coalesce((extract(epoch from max(created)) * 1000000)::bigint * 1000, 0) as ns from stage_change "
        "where candidate_id = %s and to_stage = 'PAPER'",
        (candidate_id,),
    ).fetchone()["ns"]


def record_approval(conn, candidate_id: int, *, was: str, payload: str, signature: str, key_id: str, who: str) -> None:  # fmt: skip
    """存下签好的批准，同时改阶段。目标阶段和现在一样就是续签，只多存一份批准。

    was 是签的人在屏幕上看到的阶段。看源码、输口令的工夫里可能刚好被衰减监控降级，那就不能再按原来的批。
    """
    p = json.loads(payload)
    with conn.transaction():
        conn.execute(LOCK_ACCOUNTS)
        check_account(conn, p["account_id"], candidate_id, live=True)
        now = conn.execute("select stage from candidate where id = %s for update", (candidate_id,)).fetchone()  # fmt: skip
        if now is None or now["stage"] != was:
            raise ValueError(f"候选 {candidate_id} 的阶段在签的过程中变了：看的时候是 {was}，现在是 {now and now['stage']}。查清楚再重新批")  # fmt: skip
        _move(conn, candidate_id, p["stage"], who, "人工批准", HUMAN)
        conn.execute(
            "insert into approval (candidate_id, stage, payload, signature, key_id) values (%s, %s, %s, %s, %s)",
            (candidate_id, p["stage"], payload, signature, key_id),
        )


def deployments(conn) -> list[dict]:
    """部署过的策略，带上当前阶段最新的一份批准，和最近一次从实盘降下来的时间。"""
    return conn.execute(
        "select d.strategy_id, d.candidate_id, d.paper_account_id, d.capital, d.leverage_bp, d.instruments, "
        "c.stage, c.wasm_sha256, a.payload, a.signature, a.key_id, "
        "(select max(created) from stage_change s where s.candidate_id = c.id "
        " and s.from_stage = any(%(live)s) and s.to_stage <> all(%(live)s)) as demoted_at "
        "from deployment d join candidate c on c.id = d.candidate_id "
        "left join lateral (select payload, signature, key_id from approval "
        " where candidate_id = c.id and stage = c.stage order by id desc limit 1) a on true "
        "order by d.strategy_id",
        {"live": list(LIVE_STAGES)},
    ).fetchall()
