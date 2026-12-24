"""读策略模块自己声明的 K 线周期和预热根数。

声明是模块里的 qs_spec 现算出来的，不跑模块就读不到。Python 这边没有 wasm 运行时，借用 Node 自带的：
agent 本来就要它。模块没有任何导入，碰不到文件和网络，跑飞了 10 秒停掉。
"""

import os
import subprocess

ABI = 2  # 和 libs/wasm/include/quant/wasm/abi.hpp 的 SpecHeader 是同一版：头四个数是版本、周期、预热根数、品种数
READ = """
const { exports } = new WebAssembly.Instance(new WebAssembly.Module(require("fs").readFileSync(0)));
const at = exports.qs_spec() >>> 0;
console.log([...new Uint32Array(exports.memory.buffer.slice(at, at + 12))].join(" "));
"""


def bars(wasm: bytes) -> tuple[int, int]:
    """返回（一根 K 线几分钟，预热几根）。"""
    r = subprocess.run(["node", "-e", READ], input=wasm, capture_output=True, timeout=10, env={"PATH": os.environ["PATH"]})  # fmt: skip
    if r.returncode != 0:
        raise ValueError(f"读不出策略的声明：{r.stderr.decode(errors='replace').strip()[-500:]}")
    version, minutes, count = map(int, r.stdout.split())
    if version != ABI or not minutes or not count:
        raise ValueError(
            f"策略的声明不认识：约定版本 {version}，{minutes} 分钟一根，预热 {count} 根"
        )
    return minutes, count
