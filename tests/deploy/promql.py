"""告警规则用到的那一小部分 PromQL，照 Prometheus 的规矩算。只给测试用：本机没有 Prometheus，
可是「这些数值该不该响」一定要算一遍。规则写成永远不响，光看指标名字对不对是看不出来的。

没写过的写法就抛异常，不猜。有 promtool 的机器上，test_monitoring.py 拿同样的例子让它再算一遍，两边要一样。
ponytail: rate 和 increase 没有做「补齐窗口两头」的外推，只适合和 0 或者差得远的阈值比。
"""

import operator
import re

STEP = 5  # 秒，和 prometheus.yml 的抓取间隔一样
type Labels = frozenset[tuple[str, str]]
type Value = float | dict[Labels, float]
type Samples = dict[str, list[float]]  # 指标写全标签 → 每 5 秒一个数，最后一个是现在

# 一个指标连同花括号和时间窗算一个词，「== bool」「by (…)」也各算一个
TOKEN = re.compile(r"by \([^)]*\)|(?:==|>|<)(?: bool)?|\d[\d.]*(?:e\d+)?|[a-z_]+(?:\{[^}]*\})?(?:\[\w+\])?|\S")  # fmt: skip
OPS = {"==": operator.eq, ">": operator.gt, "<": operator.lt, "+": operator.add, "-": operator.sub,
       "*": operator.mul, "/": operator.truediv}  # fmt: skip
PRECEDENCE = [["or"], ["==", ">", "<", "== bool", "> bool", "< bool"], ["+", "-"], ["*", "/"]]  # 松的在前  # fmt: skip
MATCH = {"=": operator.eq, "!=": operator.ne, "=~": lambda have, want: bool(re.fullmatch(want, have)),
         "!~": lambda have, want: not re.fullmatch(want, have)}  # fmt: skip


def increase(v: list[float]) -> float:  # 计数器变小了是进程重启过，从 0 重新数
    return sum(b - a if b >= a else b for a, b in zip(v, v[1:], strict=False))


# 名字 → 至少要几个样本，怎么算
OVER_TIME = {"increase": (2, increase), "rate": (2, lambda v: increase(v) / (STEP * len(v) - STEP)),
             "changes": (1, lambda v: sum(a != b for a, b in zip(v, v[1:], strict=False))),
             "max_over_time": (1, max), "avg_over_time": (1, lambda v: sum(v) / len(v))}  # fmt: skip
EACH = {"abs": abs, "clamp_min": max}
GROUP = {"sum": sum, "max": max, "min": min}


def series(text: str) -> tuple[str, Labels]:
    return text.partition("{")[0], frozenset(re.findall(r'(\w+)="([^"]*)"', text))


def apply(a: Value, b: Value, f) -> Value:
    """两边按完全相同的标签配对；一边是一个数，就和另一边的每一行算。"""
    if isinstance(a, dict) and isinstance(b, dict):
        return {k: float(f(a[k], b[k])) for k in a.keys() & b.keys()}
    if isinstance(a, dict):
        return {k: float(f(v, b)) for k, v in a.items()}
    return {k: float(f(a, v)) for k, v in b.items()} if isinstance(b, dict) else float(f(a, b))


def evaluate(expr: str, samples: Samples) -> Value:
    tokens = [*TOKEN.findall(expr), ""]
    data = [(*series(k), v) for k, v in samples.items()]

    def take(*want: str) -> str:
        if want and tokens[0] not in want:
            raise ValueError(f"看不懂「{tokens[0]}」，这里应该是 {want}：{expr}")
        return tokens.pop(0)

    def select(text: str) -> tuple[dict[Labels, list[float]], str]:
        name, where, window = re.fullmatch(r"([a-z_]+)(?:\{(.*)\})?(?:\[(\w+)\])?", text).groups()
        want = re.findall(r'(\w+)(=~|!~|!=|=)"([^"]*)"', where or "")
        rows = {have: v for n, have, v in data if n == name and all(MATCH[how](dict(have).get(k, ""), w) for k, how, w in want)}  # fmt: skip
        return rows, window

    def primary() -> Value:
        word = take()
        if word == "(":
            value = binary(0)
            take(")")
            return value
        if re.match(r"\d", word):
            return float(word)
        if not re.match("[a-z]", word):
            raise ValueError(f"看不懂「{word}」：{expr}")
        by = re.findall(r"\w+", take())[1:] if tokens[0].startswith("by ") else []
        if not by and tokens[0] != "(":
            rows, window = select(word)
            if window:
                raise ValueError(f"时间窗外面要有函数：{expr}")
            return {k: v[-1] for k, v in rows.items()}
        take("(")
        if word in OVER_TIME:
            least, f = OVER_TIME[word]
            rows, window = select(take())
            n = int(window[:-1]) * {"s": 1, "m": 60, "h": 3600}[window[-1]] // STEP
            value = {k: float(f(v[-n:])) for k, v in rows.items() if len(v[-n:]) >= least}
        elif word in GROUP:
            groups: dict[Labels, list[float]] = {}
            for have, v in binary(0).items():
                groups.setdefault(frozenset(x for x in have if x[0] in by), []).append(v)
            value = {k: float(GROUP[word](v)) for k, v in groups.items()}
        else:
            value = binary(0)
            args = [binary(0)] if tokens[0] == "," and take() else []
            value = {k: EACH[word](v, *args) for k, v in value.items()}
        take(")")
        return value

    def binary(level: int) -> Value:
        if level == len(PRECEDENCE):
            return primary()
        left = binary(level + 1)
        while tokens[0] in PRECEDENCE[level]:
            op = take()
            right = binary(level + 1)
            if op == "or":
                left = right | left
            elif op in ("==", ">", "<"):  # 不带 bool 的只是筛选，留下的还是左边原来的数
                keep = apply(left, right, OPS[op])
                left = {k: v for k, v in left.items() if keep.get(k)}
            else:
                left = apply(left, right, OPS[op.split()[0]])
        return left

    value = binary(0)
    take("")
    return value
