"""所有模型调用的唯一出口：先看预算，再转给真正的接口，按用量入账。

OpenEvolve 只认识一个 OpenAI 兼容地址，所以在 127.0.0.1 上起一个转发给它用；写策略说明的脚本
直接调 Meter。

要等的时候（预算用完、接口限流）不返回错误，而是把请求扣住：OpenEvolve 收到任何错误都会把这一代
算作失败，那是白白丢掉一次尝试；让它自己重试又会空转。它那边的超时设得很长、重试关掉（见 run.py）。
"""

import hmac
import json
import logging
import select
import socket
import threading
import time
import uuid
from collections.abc import Callable
from dataclasses import dataclass
from decimal import ROUND_UP, Decimal
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from secrets import token_hex
from urllib.parse import urlsplit

import httpx
import psycopg

from research.registry import store

log = logging.getLogger(__name__)
logging.getLogger("httpx").setLevel(logging.WARNING)

POLL_S = 5.0  # 停在预算上时，隔多久再看一次账（新的一天、或者有人调高了上限）
BACKOFF_S = 5.0  # 接口出错后第一次等多久，之后翻倍
BACKOFF_MAX_S = 300.0
TIMEOUT_S = 600.0  # 等一次回复最多多久
MAX_TIMEOUTS = 3  # 同一个请求超时这么多次就放弃：每次都可能已经扣了钱
MAX_REFUSALS = 5  # 接口连续拒绝这么多次（Key 不对、模型名写错、没有用量），就不是个别请求的问题了
UNKNOWN_BILL = {408, 504, 524}  # 网关等不及了：后面的模型可能已经跑完并计费


@dataclass(frozen=True)
class Price:
    """每百万 token 多少美元。"""

    input: Decimal
    output: Decimal

    def cost(self, prompt: int, output: int) -> Decimal:
        usd = (prompt * self.input + output * self.output) / 1_000_000
        return usd.quantize(Decimal("0.000001"), ROUND_UP)


@dataclass(frozen=True)
class Reply:
    status: int
    body: bytes

    @classmethod
    def error(cls, status: int, message: str) -> "Reply":
        return cls(status, json.dumps({"error": {"message": message}}, ensure_ascii=False).encode())


class NotNow(Exception):
    """现在发不了，调用方又不想等（或者已经走了）。"""


def tokens_used(body: bytes) -> tuple[int, int] | None:
    """回复里的（输入，输出）token 数，读不出来是 None。"""
    try:
        usage = json.loads(body)["usage"]
        prompt, output = usage["prompt_tokens"], usage["completion_tokens"]
        # 有的接口不把思考的 token 算进 completion_tokens，只体现在总数里
        output = max(output, usage.get("total_tokens", 0) - prompt)
    except (ValueError, KeyError, TypeError):
        return None
    ok = all(type(n) is int and n >= 0 for n in (prompt, output))
    return (prompt, output) if ok else None


def has_answer(body: bytes) -> bool:
    try:
        return isinstance(json.loads(body)["choices"][0]["message"], dict)
    except (ValueError, LookupError, TypeError):
        return False


class Meter:
    def __init__(
        self, database_url: str, base_url: str, key: str, prices: dict[str, Price], source: str
    ):
        url = urlsplit(base_url)
        if url.scheme != "https" and url.hostname not in ("127.0.0.1", "localhost"):
            raise ValueError("模型接口的地址要用 https，否则 Key 是明文传的")
        self.database_url, self.prices, self.source = database_url, prices, source
        self.url = base_url.rstrip("/") + "/chat/completions"
        self._key = key
        self._http = httpx.Client(
            headers={"Authorization": f"Bearer {key}", "Content-Type": "application/json"},
            timeout=httpx.Timeout(TIMEOUT_S, connect=10),
        )
        self.fatal = ""  # 不为空：再发也没有意义，原因在里面
        self.closing = threading.Event()
        self._refusals = 0
        self._waiting: dict[str, tuple[str, str]] = {}  # 哪些请求正扣着，各自为什么
        self._sending = 0
        self._cond = threading.Condition()

    def state(self) -> tuple[str, str]:
        """（状态，原因）。有一个请求停在预算上，就算暂停：别的请求走到这一步也会停。"""
        waiting = list(self._waiting.values())
        for kind in ("paused_budget", "waiting_upstream"):
            if reasons := [r for k, r in waiting if k == kind]:
                return kind, reasons[0]
        return "running", ""

    # ---- 账

    def _over_budget(self) -> str:
        with store.connect(self.database_url) as conn:
            row = conn.execute("select spent_usd, daily_usd from llm_today").fetchone()
        if row["daily_usd"] is None:
            raise RuntimeError("llm_budget 是空的，不知道每天能花多少")
        if row["spent_usd"] < row["daily_usd"]:
            return ""
        return f"今天已花 {row['spent_usd']} 美元，上限 {row['daily_usd']}。UTC 零点以后、或者调高 llm_budget 以后继续"

    def _open(self, call: tuple, model: str, prompt: int, output: int) -> None:
        with store.connect(self.database_url) as conn:
            conn.execute(
                "insert into evolve_llm_call values (%s, %s, %s, %s, %s, %s, %s)",
                (*call, model, prompt, output, self.prices[model].cost(prompt, output)),
            )

    def _book(self, call: tuple, model: str, used: tuple[int, int] | None, billed: bool = True) -> None:  # fmt: skip
        """入账并划掉在途的那条。used 是 None 表示不知道用了多少，按上限记；billed=False 是确定没花钱。

        库连不上就一直试：钱已经花了，不能当没发生。进程要退出时才放弃，在途那条留着，下次启动按上限记。
        """
        while True:
            try:
                with store.connect(self.database_url) as conn, conn.transaction():
                    if billed and used is not None:
                        conn.execute(
                            "insert into llm_usage (source, run_id, entry_id, model, prompt_tokens, output_tokens, cost_usd) "
                            "values (%s, %s, %s, %s, %s, %s, %s) on conflict do nothing",
                            (*call, model, *used, self.prices[model].cost(*used)),
                        )
                    elif billed:
                        _book_at_most(conn, "source = %s and run_id = %s and entry_id = %s", call)
                    conn.execute(
                        "delete from evolve_llm_call where source = %s and run_id = %s and entry_id = %s",
                        call,
                    )
                return
            except psycopg.OperationalError as e:
                log.error("费用没记上，库连不上，继续试：%s", e)
                if self.closing.wait(2):
                    return

    def settle_leftovers(self, run_id: str | None = None) -> int:
        """上次没来得及入账的，按上限记。run_id 不给就是这个来源的全部。"""
        where, args = "source = %s", (self.source,)
        if run_id is not None:
            where, args = "source = %s and run_id = %s", (self.source, run_id)
        with store.connect(self.database_url) as conn, conn.transaction():
            n = _book_at_most(conn, where, args)
            conn.execute(f"delete from evolve_llm_call where {where}", args)
        if n:
            log.warning("有 %d 次模型调用没等到结果，费用按上限记", n)
        return n

    # ---- 发

    def call(
        self, body: dict, run_id: str, gone: Callable[[], bool] = lambda: False, patient: bool = True
    ) -> Reply:  # fmt: skip
        """发一次。patient=False 时，凡是要等的情况都抛 NotNow。gone 返回真表示调用方已经走了，不再发。"""
        model = body.get("model")
        if model not in self.prices:
            return Reply.error(400, f"模型 {model!r} 没有配置单价，不能调用")
        if body.get("stream"):
            return Reply.error(400, "不支持流式响应")
        output = body.get("max_completion_tokens") or body.get("max_tokens")
        if type(output) is not int or output <= 0 or body.get("n", 1) != 1:
            return Reply.error(400, "要写 max_tokens，n 只能是 1，否则算不出最多会花多少")
        payload = json.dumps(body, ensure_ascii=False).encode()
        ticket = uuid.uuid4().hex

        def hold(kind: str, reason: str, seconds: float) -> None:
            if self._waiting.get(ticket) != (kind, reason):
                log.warning("%s：%s", {"paused_budget": "预算暂停", "waiting_upstream": "等模型接口"}[kind], reason)  # fmt: skip
            self._waiting[ticket] = (kind, reason)
            if not patient:
                raise NotNow(reason)
            until = time.monotonic() + seconds
            while (left := until - time.monotonic()) > 0:
                if self.closing.wait(min(left, 0.5)) or gone():
                    raise NotNow(reason)

        errors = timeouts = 0
        try:
            while True:
                if self.closing.is_set() or self.fatal:
                    return Reply.error(503, self.fatal or "正在退出")
                if gone():
                    raise NotNow("调用方已经走了")
                call = (self.source, run_id, uuid.uuid4().hex)
                try:
                    if reason := self._over_budget():
                        hold("paused_budget", reason, POLL_S)
                        continue
                    # 一个 token 至少一个字节，所以请求的字节数是输入 token 数的上限
                    self._open(call, model, len(payload), output)
                except psycopg.OperationalError as e:
                    hold("waiting_upstream", f"记账的库连不上，不记账就不发：{e}", POLL_S)
                    continue
                self._waiting.pop(ticket, None)
                with self._cond:
                    self._sending += 1
                try:
                    r, why, unknown = self._send(payload)
                    ok = r is not None and r.status_code == 200
                    used = tokens_used(r.content) if ok else None
                    self._book(call, model, used, billed=ok or unknown)
                finally:
                    with self._cond:
                        self._sending -= 1
                        self._cond.notify_all()
                if ok and used and has_answer(r.content):
                    self._refusals = 0
                    return Reply(200, r.content)
                if ok:
                    lack = "回答（choices 是空的或者不对）" if used else "用量，没法记账"
                    return self._refused(502, f"接口的回复里没有{lack}：{why}")
                if unknown:
                    timeouts += 1
                    if timeouts >= MAX_TIMEOUTS:
                        return Reply.error(504, f"超时 {timeouts} 次，放弃这个请求：{why}")
                elif r is not None and r.status_code != 429 and r.status_code < 500:
                    return self._refused(r.status_code, why)
                # ponytail: 限流和 5xx 一直重试。要是某一个请求永远 500，会占住一个 worker，重启才放手
                delay = min(BACKOFF_S * 2**errors, BACKOFF_MAX_S)
                if r is not None and (after := r.headers.get("retry-after", "")).isdigit():
                    delay = max(delay, min(int(after), 3600))
                errors += 1
                hold("waiting_upstream", why, delay)
        except NotNow:
            raise
        except Exception as e:  # 没想到的错（表不在、没权限）下一个请求也过不去，停下来让人看
            self.fatal = f"转发出错：{e!r}"
            raise
        finally:
            self._waiting.pop(ticket, None)

    def _send(self, payload: bytes) -> tuple[httpx.Response | None, str, bool]:
        """（回复，说明，是不是可能已经扣了钱却不知道多少）。"""
        try:
            r = self._http.post(self.url, content=payload)
        except (httpx.ConnectError, httpx.ConnectTimeout) as e:
            return None, f"连不上：{e!r}", False
        except httpx.HTTPError as e:
            return None, f"等回复时断了：{e!r}", True
        # 接口的报错里可能带着 Key，不能进日志。先替换再截断，否则 Key 正好被截断时认不出来
        why = f"HTTP {r.status_code} {r.text.replace(self._key, '***')[:300]}"
        return r, why, r.status_code in UNKNOWN_BILL

    def _refused(self, status: int, why: str) -> Reply:
        self._refusals += 1
        log.error("模型接口拒绝了请求：%s", why)
        if self._refusals >= MAX_REFUSALS:
            self.fatal = f"模型接口连续拒绝 {self._refusals} 次：{why}"
        return Reply.error(status, why)

    def close(self, wait_s: float = 60) -> None:
        """不再发新的，等在途的回来入账。等不到的由 settle_leftovers 按上限记。"""
        self.closing.set()
        with self._cond:
            self._cond.wait_for(lambda: self._sending == 0, wait_s)


def _book_at_most(conn, where: str, args: tuple) -> int:
    return conn.execute(
        "insert into llm_usage (source, run_id, entry_id, model, prompt_tokens, output_tokens, cost_usd, created) "
        "select source, run_id, entry_id, model, max_prompt_tokens, max_output_tokens, max_usd, created "
        f"from evolve_llm_call where {where} on conflict do nothing",
        args,
    ).rowcount


class Proxy:
    """只监听 127.0.0.1。口令是每次启动现生成的，本机别的程序不能拿它花钱。"""

    def __init__(self, meter: Meter, run_id: str):
        self.meter, self.run_id, self.token = meter, run_id, token_hex(16)
        proxy = self

        class Handler(BaseHTTPRequestHandler):
            def do_POST(self):
                body = self.rfile.read(int(self.headers.get("Content-Length") or 0))
                try:
                    reply = proxy._handle(self, body)
                except NotNow:  # 调用方断开了，或者正在退出：直接关连接
                    return
                try:
                    self.send_response(reply.status)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(reply.body)))
                    self.end_headers()
                    self.wfile.write(reply.body)
                except ConnectionError:
                    log.warning("回复到的时候调用方已经走了（费用照记）")

            def log_message(self, *args):
                pass

        class Server(ThreadingHTTPServer):
            daemon_threads = True
            request_queue_size = 64

        self._server = Server(("127.0.0.1", 0), Handler)
        self.url = f"http://127.0.0.1:{self._server.server_address[1]}/v1"
        threading.Thread(target=self._server.serve_forever, daemon=True).start()

    def _handle(self, request: BaseHTTPRequestHandler, body: bytes) -> Reply:
        given = request.headers.get("Authorization", "")
        if not hmac.compare_digest(given.encode(), f"Bearer {self.token}".encode()):
            return Reply.error(401, "口令不对")
        if request.path != "/v1/chat/completions":
            return Reply.error(404, "只转发 /v1/chat/completions")
        try:
            parsed = json.loads(body)
        except ValueError:
            parsed = None
        if not isinstance(parsed, dict):
            return Reply.error(400, "请求不是 JSON 对象")

        def gone() -> bool:
            sock = request.connection
            try:
                return bool(select.select([sock], [], [], 0)[0]) and not sock.recv(
                    1, socket.MSG_PEEK
                )
            except ConnectionError:
                return True

        return self.meter.call(parsed, self.run_id, gone)

    def close(self) -> None:
        self.meter.close()
        self._server.shutdown()
        self._server.server_close()
        self.meter.settle_leftovers(self.run_id)
