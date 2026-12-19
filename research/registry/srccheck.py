"""编译前的源码检查：策略源码是模型写的，按不可信对待。

`forbid(unsafe_code)` 管不住编译期：一句 `include_str!("某个路径")` 就能把这台机器上的文件
带进模块或编译报错里，再传回给模型。这里按「词」整份扫描（注释和字符串也算），宁可误拒不漏放。
自定义宏一并禁止：没有宏就没法把被禁的词拆开再拼起来，按词匹配才是严格的。
"""

import re

MAX_BYTES = 64 * 1024

BANNED = {
    "include": "编译期读文件",
    "include_str": "编译期读文件",
    "include_bytes": "编译期读文件",
    "env": "编译期读环境变量",
    "option_env": "编译期读环境变量",
    "mod": "只允许内联模块 `mod 名字 { … }`，不能指向别的文件",
    "macro_rules": "不允许自定义宏",
    "macro": "不允许自定义宏",
    "cfg_attr": "不允许条件属性",
    "unsafe": "不允许不安全代码",
    "extern": "不允许外部函数和外部 crate",
    "asm": "不允许内联汇编",
    "global_asm": "不允许内联汇编",
    "naked_asm": "不允许内联汇编",
    "no_mangle": "不允许改导出符号",
    "export_name": "不允许改导出符号",
    "link_section": "不允许改导出符号",
}
_WORD = re.compile(r"\b(" + "|".join(sorted(BANNED, key=len, reverse=True)) + r")\b")
_INLINE_MOD = re.compile(r"\s+\w+\s*\{")  # `mod 名字 {`：内联模块不读别的文件，放行


def check(source: str) -> list[str]:
    """返回问题列表，空表示通过。"""
    if len(source.encode()) > MAX_BYTES:
        return [f"源码超过 {MAX_BYTES} 字节"]
    return [
        f"第 {source.count(chr(10), 0, m.start()) + 1} 行：不允许出现 `{m.group(1)}`（{BANNED[m.group(1)]}）"
        for m in _WORD.finditer(source)
        if not (m.group(1) == "mod" and _INLINE_MOD.match(source, m.end()))
    ]
