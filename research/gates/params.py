"""从策略源码里认出可调参数，并逐个改动。

约定：可调参数写成 `const 名字: 类型 = 数字;`。单位换算这类不该动的，在同一行注释里写「固定」。
正文里散落的数字没法改动着测，所以要求先提成常量；只放行 0、1、2 这类几乎不可能是参数的。
"""

import re
from dataclasses import dataclass

_CONST = re.compile(
    r"^[ \t]*const\s+(\w+)\s*:\s*(usize|isize|[iu]\d+|f32|f64)\s*=\s*(-?\d[\d_]*(?:\.\d+)?(?:e-?\d+)?)\s*;(.*)$",
    re.M,
)
# 前面是单个点的不算（元组下标 x.0），两个点的要算（切片 c[..20]）
_NUMBER = re.compile(r"(?<!\w)(?<!(?<!\.)\.)\d[\d_]*(?:\.\d+)?(?:e-?\d+)?")
_FIXED = re.compile(r"^[ \t]*(const\s[^;\n]*);[^\n]*//[^\n]*固定[^\n]*$", re.M)
# 单个品种编号，或者一串：多币种策略的名单写成 [InstrumentId; 61] 或 &[InstrumentId]
_INSTRUMENT = re.compile(
    r"\bconst\s+\w+\s*:\s*(?:InstrumentId|(?:&\s*)?\[\s*InstrumentId\s*(?:;\s*\d+\s*)?\])\s*=[^;]*;"
)
_HARMLESS = {0.0, 0.5, 1.0, 2.0}  # 24 和 100 不能放行：均线正好会取这两个数


@dataclass(frozen=True)
class Param:
    name: str
    kind: str
    text: str
    span: tuple[int, int]

    def shifted(self, ratio: float) -> str:
        """按比例改动后的写法。整数至少改 1。"""
        value = float(self.text.replace("_", ""))
        moved = value * (1 + ratio)
        if self.kind.startswith("f"):
            return repr(moved)
        step = round(moved) - round(value) or (1 if moved > value else -1)
        return str(round(value) + step)


def _blank(m: re.Match) -> str:
    return re.sub(r"[^\n]", " ", m.group())  # 换成等长的空白，行号和位置不变


def _code_only(source: str) -> str:
    """去掉测试模块、注释和字符串。"""
    source = re.sub(r"#\[cfg\(test\)\].*\Z", _blank, source, flags=re.S)
    return re.sub(r"//[^\n]*|/\*.*?\*/|\"(?:\\.|[^\"\\])*\"", _blank, source, flags=re.S)


def find(source: str) -> list[Param]:
    code = _code_only(source)
    return [
        Param(m[1], m[2], m[3], m.span(3))
        for m in _CONST.finditer(source)
        if code[m.start(3)] != " " and "固定" not in m[4] and float(m[3].replace("_", "")) != 0
    ]


def fixed(source: str) -> list[str]:
    """标了「固定」、没有参加扰动的常量。标记是写策略的人自己打的，所以要列给审的人看。"""
    return [m[1].strip() for m in _FIXED.finditer(source)]


def loose_numbers(source: str) -> list[str]:
    """正文里没提成常量的数字，写明在哪一行。"""
    # 能单独改动的、品种编号、标了固定的，都不算。剩下的常量（比如 10 * 5）和正文一样查
    code = _FIXED.sub(_blank, source)
    code = _INSTRUMENT.sub(_blank, _CONST.sub(_blank, _code_only(code)))
    code = re.sub(r"\bbar_minutes\s*:\s*\d+", _blank, code)
    return [
        f"第 {code.count(chr(10), 0, m.start()) + 1} 行的 {m.group()}"
        for m in _NUMBER.finditer(code)
        if float(m.group().replace("_", "")) not in _HARMLESS
    ]


def variants(source: str, ratio: float) -> list[tuple[str, str]]:
    """每个参数各往两边改一次，返回（说明，源码）。"""
    out = []
    for p in find(source):
        for r in (-ratio, ratio):
            new = p.shifted(r)
            out.append((f"{p.name} {p.text} → {new}", source[: p.span[0]] + new + source[p.span[1] :]))  # fmt: skip
    return out
