"""检查策略模块：不能有任何导入，必须导出约定的四个函数和内存，大小不超过交易进程的上限。

用法：python scripts/check_wasm.py <模块.wasm>
"""

import sys

REQUIRED = {"memory", "qs_spec", "qs_input", "qs_on_bar", "qs_panic_buf"}
MAX = 1 << 20  # 和 libs/approval/src/approval.cpp 的 kWasmMax 一样，再大交易进程不加载


def leb(data: bytes, at: int) -> tuple[int, int]:
    value = shift = 0
    while True:
        byte = data[at]
        at += 1
        value |= (byte & 0x7F) << shift
        shift += 7
        if byte < 0x80:
            return value, at


def name(data: bytes, at: int) -> tuple[str, int]:
    size, at = leb(data, at)
    return data[at : at + size].decode(), at + size


def inspect(data: bytes) -> tuple[list[str], set[str]]:
    assert data[:8] == b"\0asm\x01\0\0\0", "不是 wasm 模块"
    imports, exports, at = [], set(), 8
    while at < len(data):
        section, at = data[at], at + 1
        size, at = leb(data, at)
        end = at + size
        if section == 2:  # 导入：只取名字，一个就算失败，不用解析后面的类型
            count, cur = leb(data, at)
            if count:
                module, cur = name(data, cur)
                field, cur = name(data, cur)
                imports.append(f"{module}.{field}（共 {count} 个）")
        elif section == 7:  # 导出
            count, cur = leb(data, at)
            for _ in range(count):
                export, cur = name(data, cur)
                _, cur = leb(data, cur + 1)  # 跳过类型字节和下标
                exports.add(export)
        at = end
    return imports, exports


if __name__ == "__main__":
    data = open(sys.argv[1], "rb").read()
    imports, exports = inspect(data)
    problems = [f"有导入：{i}" for i in imports] + [
        f"缺导出：{e}" for e in sorted(REQUIRED - exports)
    ]
    if len(data) > MAX:
        problems.append(f"模块有 {len(data)} 字节，最多 {MAX}：多半是源码里写了很大的常量表")
    print("\n".join(problems) or f"通过：没有导入，导出 {sorted(exports)}")
    sys.exit(bool(problems))
