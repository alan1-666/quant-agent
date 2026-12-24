"""人工批准一个策略进实盘（晋级门 6，架构文档 §1「怎么签」）。只在开发机上由人跑。

登记库在研究机上，按「可能被人改过」对待：模块的哈希自己算，回测在本地重跑一遍，
两样对不上就不往下走。最后签的是这份字节的 sha256 加上账户、资金上限和有效期。
"""

import hashlib
import json
import tempfile
import time
import unicodedata
from collections.abc import Callable
from decimal import Decimal
from pathlib import Path

from research.approval import keys
from research.gates import evaluate
from research.mcp_server.server import DAY_NS, Config, warnings_for
from research.registry import store

GATES = {1: "打分", 2: "稳健性", 3: "锁箱", 4: "去重", 5: "模拟盘"}


class Refused(Exception):
    """不能批准。信息说明是哪一条。"""


def plain(text: str) -> str:
    """源码和说明是模型写的。去掉终端控制字符和改变文字方向的字符，免得显示出来的和真正签的不是一回事。"""
    return "".join(
        c if c in "\n\t" or unicodedata.category(c) not in ("Cc", "Cf", "Zl", "Zp") else f"<U+{ord(c):04X}>"
        for c in text
    )  # fmt: skip


def differences(here, there, path: str = "") -> list[str]:
    """两份回测结果逐项比，必须完全相等：引擎在不同机器上的结果逐字节一致，差一点就说明有东西不一样。"""
    if isinstance(here, dict) and isinstance(there, dict):
        out = []
        for k in sorted(here.keys() | there.keys()):
            if k not in here or k not in there:
                out.append(f"{path}{k}：只有{'本地' if k in here else '登记库'}有")
            else:
                out += differences(here[k], there[k], f"{path}{k}.")
        return out
    if isinstance(here, list) and isinstance(there, list) and len(here) == len(there):
        return [d for i, (a, b) in enumerate(zip(here, there, strict=True)) for d in differences(a, b, f"{path}{i}.")]  # fmt: skip
    return [] if here == there else [f"{path[:-1]}：本地 {here!r}，登记库 {there!r}"]


def rerun(cfg: Config, conn, candidate_id: int, wasm: bytes) -> dict:
    """在本地重跑登记库里最近一次成功的回测，结果一样才返回那一次。"""
    done = [b for b in store.list_backtests(conn, candidate_id) if b["status"] == "done"]
    if not done:
        raise Refused("登记库里没有这个候选跑完的回测，没有东西可比。先用 start_backtest 跑一次")
    last = done[-1]
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp)
        (out / "strategy.wasm").write_bytes(wasm)
        code, stderr = cfg.run_backtest(cfg, out / "strategy.wasm", last["params"], out)
        if code not in (0, 3):
            raise Refused(f"本地回测没跑成，退出码 {code}：{stderr.strip()[-2000:]}")
        result = {**json.loads((out / "result.json").read_text()), "risk_blocked": code == 3}
    if diff := differences(result, last["result"]):
        more = f"\n  …… 一共 {len(diff)} 处" if len(diff) > 20 else ""
        raise Refused(
            f"本地重跑的结果和登记库里任务 {last['id']} 的不一样。可能是引擎、品种信息或行情数据版本不同，"
            "也可能是登记库里的模块或结果被改过，查清楚再批：\n  "
            + "\n  ".join(plain(d) for d in diff[:20]) + more
        )  # fmt: skip
    return last


def gate_results(conn, candidate_id: int) -> dict[int, dict]:
    rows = conn.execute(
        "select distinct on (gate) gate, passed, detail, created from gate_result where candidate_id = %s order by gate, created desc",
        (candidate_id,),
    ).fetchall()
    return {r["gate"]: r for r in rows}


def notes(conn, candidate_id: int) -> str:
    """对话里提的候选，理由在 proposal；进化循环写的，说明在 strategy_note。那张表是循环自己建的，没跑过循环的库里没有。"""
    where = [("提案理由", "proposal", "rationale")]
    if conn.execute("select to_regclass('strategy_note') as t").fetchone()["t"]:
        where.append(("进化循环写的说明", "strategy_note", "text"))
    out = []
    for name, table, column in where:
        row = conn.execute(f"select {column} as text from {table} where candidate_id = %s", (candidate_id,)).fetchone()  # fmt: skip
        if row:
            out.append(f"{name}：\n{row['text']}")
    return "\n\n".join(out)


def demotions(conn, candidate_id: int) -> list[dict]:
    return conn.execute(
        "select created, who, why from stage_change where candidate_id = %s and from_stage = any(%s) and to_stage = 'PAPER' order by id",
        (candidate_id, list(store.LIVE_STAGES)),
    ).fetchall()


def cautions(params: dict, result: dict) -> list[str]:
    """这份回测哪里不能全信。和写策略的模型看到的是同一套提醒，做决定的人不能比它知道得少。"""
    cheap = [n for k, n in (("fee_mult", "手续费"), ("slip_mult", "滑点")) if params[k] < 1]
    return warnings_for(params, result) + ([f"{'、'.join(cheap)}算少了，绩效偏高"] if cheap else [])


def circuit_line(c: dict) -> str:
    """回测里没有交易机的熔断，所以单独说一句：上线多久会被它锁住。c 是 evaluate.circuit 算的。"""
    head = f"交易机的熔断（当日亏 {c['day_loss']:.1%} 只许减仓，回撤 {c['drawdown']:.1%} 停机）回测里没有算"
    if not c["starts"]:
        return f"{head}；训练段里交易不满一年，说不出多久会碰到"
    middle = f"中位第 {c['median_day']} 天" if c["median_day"] else "中位数在一年以上"
    return (
        f"{head}。按这次批的 {c['leverage_bp'] / 10**4:g} 倍杠杆，训练段里每月 1 号上线一次，{c['starts']} 次里 14 天内被锁住的 {c['within_14_days']:.0%}，"
        f"60 天内 {c['within_60_days']:.0%}，一年内 {c['within_365_days']:.0%}，{middle}。锁住以后要人恢复，上面的收益和夏普就不是实际会跑出来的"
    )


def approve(
    cfg: Config, conn, candidate_id: int, *, stage: str, account_id: int, capital: int, leverage_bp: int, days: int,
    who: str, sign: Callable[[str], dict], ask: Callable[[str], str] = input, show: Callable[[str], None] = print,
    clock: Callable[[], int] = time.time_ns,
) -> None:  # fmt: skip
    """capital 的单位是 10^-8。sign 收到要签的内容，返回 approval.json 的内容。"""
    if stage not in store.LIVE_STAGES:
        raise Refused(f"只有 {'、'.join(store.LIVE_STAGES)} 要批准")
    if min(account_id, capital, leverage_bp, days) <= 0:
        raise Refused("账户、资金、杠杆和有效天数都要大于 0")
    store.check_account(conn, account_id, candidate_id, live=True)  # 签完存的时候还会再查一次
    cand = store.get(conn, candidate_id)
    deployed = next((d for d in store.deployments(conn) if d["candidate_id"] == candidate_id), None)
    if cand is None or deployed is None:
        raise Refused(f"候选 {candidate_id} 不存在，或者没有进过模拟盘")
    now = cand["stage"]
    if stage != now and (now, stage) not in store.HUMAN:
        raise Refused(f"现在是 {now}，不能直接批到 {stage}")
    wasm = store.wasm(conn, candidate_id)
    sha = hashlib.sha256(wasm).hexdigest()
    if sha != cand["wasm_sha256"]:
        raise Refused(f"登记库里的模块和它自己记的哈希对不上：算出来 {sha}，记的是 {cand['wasm_sha256']}")  # fmt: skip
    gates = gate_results(conn, candidate_id)
    if missing := [f"门 {g}（{n}）" for g, n in GATES.items() if g not in gates or not gates[g]["passed"]]:  # fmt: skip
        raise Refused(f"没过或没跑：{'、'.join(missing)}")
    if gates[5]["detail"].get("start_ns", 0) < store.entered_paper(conn, candidate_id):
        raise Refused("门 5 的结果是上一次进模拟盘时的，不算数。降级回来以后要重新跑满，再跑一次门 5")  # fmt: skip
    show("本地重跑回测 ……")
    job = rerun(cfg, conn, candidate_id, wasm)
    # 门 2 里那份是 1 倍杠杆的。杠杆是批的人现在定的，倍数越高锁得越早，所以按要批的倍数重算
    train = evaluate.backtest(cfg, wasm, *evaluate.train_range(cfg))
    locked = evaluate.circuit(train, evaluate.rules()["circuit"], leverage_bp)

    money = f"{Decimal(capital).scaleb(-8).normalize():,f}"
    show(f"==== 源码 ====\n{plain(cand['source'])}")
    show(
        f"==== 策略说明 ====\n{plain(notes(conn, candidate_id)) or '没有。说不出道理的策略不该批'}"
    )
    show("==== 晋级门 ====")
    for g, r in gates.items():
        show(f"门 {g}（{GATES[g]}）过，{r['created']:%Y-%m-%d}\n  {plain(json.dumps(r['detail'], ensure_ascii=False))}")  # fmt: skip
    if fell := demotions(conn, candidate_id):
        show("==== 从实盘降下来过 ====")
        for r in fell:
            show(f"{r['created']:%Y-%m-%d}，{plain(r['who'])}：{plain(r['why'])}")
    m, p = job["result"]["metrics"], job["params"]
    show(
        f"==== 回测（本地重跑，和登记库任务 {job['id']} 逐项一致）====\n"
        f"{plain(str(p['from']))} 到 {plain(str(p['to']))}，收益 {m['total_return']:.1%}，夏普 {m['sharpe']:.2f}，最大回撤 {m['max_drawdown']:.1%}\n"
        f"全部参数 {plain(json.dumps(p, ensure_ascii=False))}"
    )
    show(f"熔断：{circuit_line(locked)}")
    for w in cautions(p, job["result"]):
        show(f"！！注意：{plain(w)}")
    show(
        f"==== 要批准的 ====\n候选 {candidate_id}，策略 {deployed['strategy_id']}，品种 {plain(str(deployed['instruments']))}\n"
        f"sha256 {sha}\n阶段 {now} → {stage}\n实盘账户 {account_id}，资金上限 {money}，杠杆上限 {leverage_bp / 10**4:g} 倍，有效 {days} 天"
    )
    phrase = f"批准候选 {candidate_id} 进入 {stage}，账户 {account_id}，资金 {money}"
    if ask(f"确认的话，把下面这句原样输入：\n{phrase}\n> ").strip() != phrase:
        raise Refused("确认的文字不一致，没有签")
    issued = clock()
    signed = sign(keys.make_payload(
        sha256=sha, stage=stage, strategy_id=deployed["strategy_id"], account_id=account_id, max_capital=capital,
        max_leverage_bp=leverage_bp, issued_at_ns=issued, expires_at_ns=issued + days * DAY_NS,
    ))  # fmt: skip
    store.record_approval(conn, candidate_id, was=now, **signed, who=who)
    show("已签名并写进登记库。交易机下一次拉取时生效")
