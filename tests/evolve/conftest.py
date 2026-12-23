import json
import os
import re
import shutil
import sys
import threading
import time
import uuid
from datetime import date
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

import numpy as np
import pytest

from research.data import colfile
from research.evolve.run import init_schema
from research.mcp_server.server import DAY_NS, REPO
from research.registry import store

KEY = uuid.uuid4().hex


@pytest.fixture
def db():
    """一个干净的 schema，返回带着它的连接串。"""
    if "QUANT_DATABASE_URL" not in os.environ:
        pytest.skip("需要 Postgres：设置 QUANT_DATABASE_URL")
    base, schema = os.environ["QUANT_DATABASE_URL"], f"test_{uuid.uuid4().hex[:12]}"
    with store.connect(base) as c:
        c.execute(f"create schema {schema}")
    url = f"{base}{'&' if '?' in base else '?'}options=-csearch_path%3D{schema}"
    with store.connect(url) as c:
        init_schema(c)
    yield url
    with store.connect(base) as c:
        c.execute(f"drop schema {schema} cascade")


class FakeModel:
    """本机假的 OpenAI 兼容接口。answer(第几次, 请求) 返回 (状态码, 响应头, 响应体)。"""

    def __init__(self):
        self.requests: list[dict] = []
        self.keys: list[str] = []
        self.answer = lambda n, req: ok("好")
        fake, lock = self, threading.Lock()

        class Handler(BaseHTTPRequestHandler):
            def do_POST(self):
                req = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                with lock:
                    fake.requests.append(req)
                    fake.keys.append(self.headers["Authorization"])
                    n = len(fake.requests)
                status, headers, body = fake.answer(n, req)
                data = body if isinstance(body, bytes) else json.dumps(body).encode()
                try:
                    self.send_response(status)
                    for k, v in headers.items():
                        self.send_header(k, v)
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)
                except ConnectionError:
                    pass

            def log_message(self, *args):
                pass

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.server.daemon_threads = True
        self.url = f"http://127.0.0.1:{self.server.server_address[1]}/v1"
        threading.Thread(target=self.server.serve_forever, daemon=True).start()


def ok(text: str, prompt: int = 1000, output: int = 100, **choice):
    return 200, {}, {
        "id": "x", "object": "chat.completion", "created": 0, "model": "fake",
        "choices": [{"index": 0, "finish_reason": "stop", "message": {"role": "assistant", "content": text}} | choice],
        "usage": {"prompt_tokens": prompt, "completion_tokens": output, "total_tokens": prompt + output},
    }  # fmt: skip


@pytest.fixture
def model():
    m = FakeModel()
    yield m
    m.server.shutdown()
    m.server.server_close()


# ---- 固定的几种改法。每种都把同样两行整行换掉，所以不管父代是什么样，改完的结果只由种类和 n 决定

LATEST = {
    "good": "let latest = closes[0];",
    "compile": "let latest: u8 = closes[0];",
    "trap": "let latest = closes[LOOKBACK + 1];",
    "fuel": "let latest: f64 = loop { core::hint::spin_loop() };",
    "source_check": 'let latest = include_str!("/etc/passwd");',
}


def edit(req: dict, kind: str, n: int) -> str:
    """照 OpenEvolve 要的格式回一段改动。"""
    if kind == "junk":
        return "我想不出来怎么改。"
    program = re.findall(r"# Current Program\n```rust\n(.*?)\n```", req["messages"][1]["content"], re.S)[-1]  # fmt: skip
    changes = {r"const BTCUSDT: InstrumentId = .*": "const BTCUSDT: InstrumentId = 2;"}
    if kind != "outside":
        changes = {r"const LOOKBACK: usize = .*": f"const LOOKBACK: usize = {n};",
                   r" *let latest.*": "        " + LATEST[kind]}  # fmt: skip
    out = [f"这次的改法：{kind}"]
    for pattern, new in changes.items():
        old = re.search(rf"^{pattern}$", program, re.M)[0]
        out.append(f"<<<<<<< SEARCH\n{old}\n=======\n{new}\n>>>>>>> REPLACE")
    return "\n\n".join(out)


# ---- 真的回测程序，假的行情

LOCKBOX = date.fromisoformat(
    json.loads((REPO / "config/research.json").read_text())["lockbox_start"]
)


@pytest.fixture(scope="session")
def market(tmp_path_factory):
    """锁箱之前 500 天、之后 60 天的假行情。锁箱里价格是平时的几百倍，漏出来一眼就能看见。"""
    root = tmp_path_factory.mktemp("market")
    days, tail = 500, 60
    n = (days + tail) * 1440
    t0 = ((LOCKBOX - date(1970, 1, 1)).days - days) * DAY_NS
    rng = np.random.default_rng(7)
    # 每十天换一次方向的趋势，加上噪声：动量策略有的赚，也有几十笔以上的成交
    drift = np.repeat(rng.choice([-1, 1], (days + tail) // 10), 14_400) * 1.5e-5
    price = 50_000 * np.exp(np.cumsum(drift + rng.normal(0, 6e-4, n)))
    price[days * 1440 :] *= 700
    close = np.round(price * 100).astype("<i8")
    opened = np.concatenate([close[:1], close[:-1]])
    opened[days * 1440] = close[days * 1440]
    colfile.write_dataset(root / "col/binance_um/BTCUSDT/bars", {
        "open_time_ns": t0 + np.arange(n, dtype="<i8") * 60_000_000_000,
        "open": opened, "high": np.maximum(opened, close) + 100, "low": np.minimum(opened, close) - 100, "close": close,
        "volume": np.full(n, 1000.0)})  # fmt: skip
    k = (days + tail) * 3
    at = np.arange(k) * 480
    colfile.write_dataset(root / "col/binance_um/BTCUSDT/funding", {
        "funding_time_ns": t0 + at.astype("<i8") * 60_000_000_000, "rate": np.full(k, 1000, dtype="<i8"), "price": opened[at]})  # fmt: skip
    (root / "refdata.json").write_text(json.dumps({"instruments": [{
        "id": 1, "venue": "binance_um", "kind": "perp", "symbol": "BTCUSDT", "price_exp": 2, "qty_exp": 3, "tick": "0.10",
        "lot": "0.001", "min_notional": "50", "maker_fee": "0.0002", "taker_fee": "0.0005", "slippage": "0.0002"}]}))  # fmt: skip
    return root


@pytest.fixture
def world(db, market, tmp_path, monkeypatch):
    """指到假行情和临时目录的环境变量，子进程照样继承。"""
    shutil.copy(market / "refdata.json", tmp_path)
    for k, v in {
        "QUANT_DATABASE_URL": db, "QUANT_DATA_DIR": market / "col", "QUANT_REFDATA": tmp_path / "refdata.json",
        "QUANT_RUNS_DIR": tmp_path / "jobs", "PYTHONPATH": REPO,
    }.items():  # fmt: skip
        monkeypatch.setenv(k, str(v))
    return tmp_path


PYTHON = [sys.executable, "-m", "research.evolve"]


def alive(pid: int) -> bool:
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    return True


def until(what, why: str, seconds: float = 10, every: float = 0.1) -> None:
    end = time.monotonic() + seconds
    while not what():
        assert time.monotonic() < end, why
        time.sleep(every)
