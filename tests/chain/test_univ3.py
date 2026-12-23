"""样例 pool_logs.json 是 Arbitrum 上真实的 60 条连续事件（原始日志，只留了用到的字段）。"""

import json
import random
import threading
import traceback
from decimal import Decimal, getcontext
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

import httpx
import polars as pl
import pytest

from research.chain import bars
from research.chain import univ3 as u
from research.chain import v3math as m

LOGS = json.loads((Path(__file__).parent / "pool_logs.json").read_text())
ROWS = [u.decode(log) for log in LOGS]


def report(rows) -> u.Report:
    r = u.Report()
    u.check_events(rows, r)
    return r


# ---- 公式 ----


def test_one_step_formulas_against_high_precision_decimals():
    getcontext().prec = 120
    rng = random.Random(7)
    for _ in range(300):
        p = int(m.Q96 * rng.uniform(3e-5, 8e-5))  # WETH/USDC 的量级
        liquidity = rng.randrange(10**16, 10**20)
        zero_for_one = rng.random() < 0.5
        amount = rng.randrange(1, 10**19 if zero_for_one else 10**10)
        q, out = m.swap_exact_in(p, liquidity, amount, zero_for_one, 500)
        net = Decimal(amount * 999_500 // 1_000_000)
        s, big = Decimal(p) / m.Q96, Decimal(liquidity)
        if zero_for_one:
            t = big * s / (big + net * s)
            exact_out = big * (s - t)
        else:
            t = s + net / big
            exact_out = big * (1 / s - 1 / t)
        assert abs(Decimal(q) - t * m.Q96) <= 1
        # 得到的数量永远向下取整：不多给，误差只来自价格取整的那一个单位
        slack = 2 + big / m.Q96 * (1 if zero_for_one else 1 / (s * t))
        assert -slack <= out - exact_out <= 0 or abs(out - exact_out) <= slack
        # 反过来：要得到这么多，投入不会比刚才多
        back_q, need = m.swap_exact_out(p, liquidity, out, zero_for_one, 500) if out else (p, 0)
        assert need <= amount
        assert back_q == p or (back_q < p) == zero_for_one


def test_asking_for_more_than_the_liquidity_is_an_error():
    with pytest.raises(ValueError, match="token0"):
        m.swap_exact_out(m.Q96, 1000, 2000, zero_for_one=False, fee=500)
    with pytest.raises(ValueError, match="token1"):
        m.swap_exact_out(m.Q96, 1000, 2000, zero_for_one=True, fee=500)


# ---- 解码 ----


def test_decode_real_logs():
    assert len(ROWS) == 60
    swap = next(r for r in ROWS if r["kind"] == "swap")
    assert int(swap["amount0"]) * int(swap["amount1"]) < 0  # 一进一出
    # 价格和 tick 是同一件事的两种写法：1.0001^tick <= 价格 < 1.0001^(tick+1)
    for r in ROWS:
        if r["kind"] == "swap":
            price = (int(r["sqrt_price_x96"]) / 2**96) ** 2
            assert (
                1.0001 ** r["tick"] * (1 - 1e-9) <= price <= 1.0001 ** (r["tick"] + 1) * (1 + 1e-9)
            )
        else:
            assert r["tick_lower"] < r["tick_upper"]
            assert r["tick_lower"] % 10 == 0 and r["tick_upper"] % 10 == 0
            assert r["sqrt_price_x96"] is None


def test_decode_refuses_reverted_logs():
    with pytest.raises(ValueError, match="回滚"):
        u.decode(LOGS[0] | {"removed": True})
    with pytest.raises(ValueError, match="区块时间"):  # 官方公共节点就是这样返回的
        u.decode(LOGS[0] | {"blockTimestamp": "0x0"})


# ---- 自检 ----


def test_every_real_swap_is_reproduced_or_explained():
    r = report(ROWS)
    assert r.problems == []
    assert {"exact_in", "exact_out", "price_limit", "crossed_tick", "mint", "burn"} <= set(r.counts)


def test_a_changed_amount_or_a_missing_swap_is_caught():
    kinds = {}  # 找一笔前后都能逐位重算的交易
    state = None
    for i, row in enumerate(ROWS):
        if row["kind"] == "swap":
            if state:
                kinds[i] = u.classify(*state, row)
            state = (int(row["sqrt_price_x96"]), int(row["liquidity"]), row["tick"])
        else:
            state = None
    good = ("exact_in", "exact_out", "price_limit")
    i = next(i for i in kinds if kinds[i] in good and kinds.get(i + 1) in good)
    assert report(ROWS[:i] + ROWS[i + 1 :]).problems
    off_by_one = ROWS[i] | {"amount0": str(int(ROWS[i]["amount0"]) + 1)}
    assert report(ROWS[:i] + [off_by_one] + ROWS[i + 1 :]).problems
    assert "重复或乱序" in report(ROWS[: i + 1] + ROWS[i:]).problems[0]
    back = ROWS[-1] | {"time_s": ROWS[0]["time_s"] - 1}
    assert "时间倒退" in report([*ROWS[:-1], back]).problems[0]


def test_liquidity_change_without_crossing_a_tick_boundary_is_a_problem():
    p = 1 << 92
    row = {
        "amount0": "10",
        "amount1": "-1",
        "sqrt_price_x96": str(p - 5),
        "liquidity": "900",
        "tick": 101,
    }
    assert u.classify(p, 1000, 105, row) == "unexplained"
    assert u.classify(p, 1000, 111, row) == "crossed_tick"


# ---- 拉取 ----


class FakeNode:
    """每 1,000 个块一条事件；一次超过 limit 条就报超限，和公共节点的行为一样。"""

    def __init__(self, head: int, limit: int = 30):
        self.head, self.limit, self.queries = head, limit, []

    def __call__(self, method, params):
        if method == "eth_blockNumber":
            return hex(self.head)
        first, last = int(params[0]["fromBlock"], 16), int(params[0]["toBlock"], 16)
        self.queries.append((first, last))
        blocks = [b for b in range(first, last + 1) if b % 1_000 == 0]
        if len(blocks) > self.limit:
            raise u.TooManyLogs("exceeds limit")
        return [LOGS[0] | {"blockNumber": hex(b)} for b in blocks]


def test_index_splits_big_ranges_resumes_and_stays_behind_the_head(tmp_path):
    node = FakeNode(head=500_000 + u.HEAD_LAG - 1)  # 安全链头正好是 499,999，最后一段刚好完整
    assert u.index(tmp_path, node, 320_000) == 4  # 从 300,000 那一段开始
    names = sorted(int(p.stem) for p in tmp_path.iterdir())
    assert names == [300_000, 350_000, 400_000, 450_000]
    df = pl.read_parquet(tmp_path / "350000.parquet")
    assert df["block"].to_list() == list(range(350_000, 400_000, 1_000))  # 拆开拉也不重不漏
    assert df.schema == u.SCHEMA

    # 少一个文件、链头又往前走：只补缺的，还差一块的那一段不拉
    (tmp_path / "350000.parquet").unlink()
    node = FakeNode(head=550_000 + u.HEAD_LAG - 2)
    assert u.index(tmp_path, node, 320_000) == 1
    assert all(350_000 <= a and b < 400_000 for a, b in node.queries)


@pytest.mark.parametrize(
    "error",  # 两个节点真实返回过的
    [
        {"code": -32000, "message": "logs matched by query exceeds limit of 10000"},
        {
            "code": -32602,
            "message": "invalid params",
            "data": "Query returned more than 20000 results. Try with this block range [0x1, 0x2].",
        },
    ],
)
def test_over_limit_errors_are_recognised_without_retrying(error):
    calls = []

    def handler(request):
        calls.append(request)
        return httpx.Response(200, json={"jsonrpc": "2.0", "id": 0, "error": error})

    with httpx.Client(transport=httpx.MockTransport(handler)) as client:
        with pytest.raises(u.TooManyLogs):
            u.http_rpc(client, 0)("eth_getLogs", [])
    assert len(calls) == 1


def test_batch_resends_only_what_failed_and_keeps_the_order():
    sent = []

    def handler(request):
        batch = json.loads(request.content)
        sent.append([q["id"] for q in batch])
        bad = {"code": 429, "message": "compute units per second"}
        return httpx.Response(
            200,
            json=[
                {"id": q["id"], "error": bad}
                if len(sent) == 1 and q["id"] % 2
                else {"id": q["id"], "result": q["params"][0] * 10}
                for q in reversed(batch)
            ],
        )

    with httpx.Client(transport=httpx.MockTransport(handler)) as client:
        assert u.post(client, "http://x", [("m", [i]) for i in range(5)], 0) == [0, 10, 20, 30, 40]
    assert sent == [[0, 1, 2, 3, 4], [1, 3]]


def test_waits_for_the_daily_quota_instead_of_giving_up(monkeypatch):
    slept = []
    monkeypatch.setattr(u.time, "time", lambda: 1_000_000.0)
    monkeypatch.setattr(u.time, "sleep", slept.append)
    replies = 20 * [  # 比普通重试的上限多：等额度不算失败
        httpx.Response(429, headers={"x-tdly-egress-remaining": "0",
                                     "x-tdly-egress-reset-timestamp": "1007200000"})
    ] + [httpx.Response(200, json={"id": 0, "result": "0x1"})]  # fmt: skip
    with httpx.Client(transport=httpx.MockTransport(lambda _: replies.pop(0))) as client:
        assert u.http_rpc(client, 0)("eth_blockNumber", []) == "0x1"
    assert slept == 20 * [7200] + [0]


KEY = "k3y0123456789abcdef"


@pytest.mark.parametrize(
    "status, body",
    [
        (401, f"Must be authenticated! /v2/{KEY}"),
        (403, "Forbidden"),
        # 2026-12-24 从现在用的网关上录的：不带密钥时它回 429，不是 401
        (429, '{"jsonrpc":"2.0","id":null,"error":{"code":-32005,"message":"Public access is temporarily limited, use an access key"}}'),
    ],
)  # fmt: skip
def test_a_node_that_wants_a_key_stops_at_once_and_the_key_stays_hidden(status, body, monkeypatch):
    calls = []
    monkeypatch.setattr(u.time, "sleep", lambda _: pytest.fail("不该等"))

    def handler(request):
        calls.append(request)
        return httpx.Response(status, text=body)

    with httpx.Client(transport=httpx.MockTransport(handler)) as client:
        rpc = u.http_rpc(client, 0, f"https://node.example/v2/{KEY}?token={KEY}")
        with pytest.raises(u.NodeRefused, match=f"node.example 不让用：HTTP {status}") as e:
            rpc("eth_getLogs", [])
    assert len(calls) == 1 and KEY not in str(e.value)


@pytest.mark.parametrize(
    "reply",
    [
        lambda: httpx.Response(400, text=f"bad path /v2/{KEY}"),
        lambda: httpx.Response(503, text=f"upstream /v2/{KEY} down"),
        lambda: httpx.Response(200, json={"id": 0, "error": {"message": f"no plan for {KEY}"}}),
        lambda: (_ for _ in ()).throw(httpx.ConnectError(f"cannot reach /v2/{KEY}")),
    ],
)
def test_no_error_carries_the_key(reply, monkeypatch):
    monkeypatch.setattr(u.time, "sleep", lambda _: None)
    with httpx.Client(transport=httpx.MockTransport(lambda _: reply())) as client:
        with pytest.raises(RuntimeError, match="node.example") as e:
            u.http_rpc(client, 0, f"https://node.example/v2/{KEY}")("eth_getLogs", [])
    assert KEY not in "".join(traceback.format_exception(e.value)) and "***" in str(e.value)


def test_node_file(tmp_path):
    path = tmp_path / "node.json"

    def put(text, mode=0o600):
        path.write_text(text)
        path.chmod(mode)

    url = f"https://node.example/v2/{KEY}"
    put(json.dumps({"nodes": [url]}))
    assert u.node_url(path, "x") == url and u.node_url(None, "x") == "x"
    for text, mode, why in [
        (json.dumps({"nodes": [url]}), 0o640, "权限 600"),
        (json.dumps({"nodes": [url, url]}), 0o600, "正好一个"),
        (json.dumps({"nodes": []}), 0o600, "正好一个"),
        (json.dumps([url]), 0o600, "正好一个"),
        (f'{{"nodes": ["{url}"', 0o600, "正好一个"),
        (json.dumps({"nodes": [f"http://node.example/{KEY}"]}), 0o600, "https"),
    ]:
        put(text, mode)
        with pytest.raises(u.NodeRefused, match=why) as e:
            u.node_url(path, "x")
        assert KEY not in "".join(traceback.format_exception(e.value))
    link = tmp_path / "link"
    link.symlink_to(path)
    for bad in (link, tmp_path / "没有"):
        with pytest.raises(u.NodeRefused, match="打不开"):
            u.node_url(bad, "x")


@pytest.mark.parametrize("module, command", [(u, ["index", "--from-block", "0"]), (bars, ["gas"])])
def test_the_command_exits_with_2_when_the_node_wants_a_key(module, command, tmp_path, capsys):
    """真的起一个本机 HTTP 服务，走命令行。退出码 2 是告诉 systemd 不用再拉起。"""

    class Handler(BaseHTTPRequestHandler):
        def do_POST(self):
            self.rfile.read(int(self.headers["content-length"]))
            self.send_response(403)
            self.end_headers()

        def log_message(self, *_):
            pass

    lake = tmp_path / "lake/uniswap_v3_arb" / u.NAME
    lake.mkdir(parents=True)
    row = dict.fromkeys(u.SCHEMA) | {"block": 1, "log_index": 0, "time_s": 60, "kind": "mint"}
    pl.DataFrame([row], schema=u.SCHEMA).write_parquet(lake / "0.parquet")
    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
        threading.Thread(target=server.serve_forever, daemon=True).start()
        node = tmp_path / "node.json"
        node.write_text(json.dumps({"nodes": [f"http://127.0.0.1:{server.server_port}/v2/{KEY}"]}))
        node.chmod(0o600)
        with pytest.raises(SystemExit) as e:
            module.main([*command, "--root", str(tmp_path), "--node-file", str(node)])
        server.shutdown()
    err = capsys.readouterr().err
    assert e.value.code == 2 and "不让用" in err and KEY not in err


def test_check_reports_missing_chunks(tmp_path):
    assert u.check(tmp_path).problems == ["还没有数据"]
    for first in (0, 100_000):
        pl.DataFrame([], schema=u.SCHEMA).write_parquet(tmp_path / f"{first}.parquet")
    assert u.check(tmp_path).problems == ["缺块 50000 到 99999"]


def test_price_at_tick_matches_the_contract():
    # 两个端点的值是 v3-core 的 TickMath.sol 里写死的
    assert m.price_at_tick(-m.MAX_TICK) == 4295128739
    assert m.price_at_tick(m.MAX_TICK) == 1461446703485210103287273052203988822378723970342
    assert m.price_at_tick(0) == m.Q96
    getcontext().prec = 80
    for tick in [s * (1 << i) for i in range(20) for s in (1, -1)] + [-203_500]:
        exact = Decimal("1.0001") ** (Decimal(tick) / 2) * m.Q96
        assert abs(m.price_at_tick(tick) / exact - 1) < Decimal("1e-9"), tick
    with pytest.raises(ValueError):
        m.price_at_tick(m.MAX_TICK + 1)


def test_crossing_a_tick_whose_net_liquidity_is_zero():
    """12-22 自检报出来的 9 笔真实交易：都越过 tick -203500，流动性没变，合约拆成两步，差在最后一位。"""
    rows = json.loads((Path(__file__).parent / "net_zero_swaps.json").read_text())
    assert len(rows) == 9
    for row in rows:
        p, liquidity, tick = int(row["before"][0]), int(row["before"][1]), row["before"][2]
        assert u.classify(p, liquidity, tick, row) == "crossed_net_zero"
        for name in ("amount0", "amount1", "sqrt_price_x96"):  # 改动最小的一位就必须报出来
            changed = {**row, name: str(int(row[name]) + 1)}
            assert u.classify(p, liquidity, tick, changed) == "unexplained", (row["block"], name)
