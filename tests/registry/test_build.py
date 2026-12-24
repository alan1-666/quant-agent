import re
import shutil
from pathlib import Path

import pytest

from research.registry import build
from scripts import check_wasm

pytestmark = pytest.mark.skipif(shutil.which("cargo") is None, reason="需要 Rust 工具链")

REPO = Path(__file__).parents[2]
SEED = (REPO / "strategies/seed/src/lib.rs").read_text()


def test_seed_builds_and_is_reproducible():
    first = build.build(SEED)
    assert first.reject_kind is None, first.detail
    assert first.wasm[:4] == b"\0asm"
    other = build.build(SEED.replace("LOOKBACK: usize = 168", "LOOKBACK: usize = 24"))
    assert other.wasm != first.wasm  # 中间编过别的，再编回来字节不变
    assert build.build(SEED).wasm == first.wasm


def test_compile_error_is_a_rejection_with_the_compiler_message():
    res = build.build(SEED.replace("let latest = closes[0];", "let latest: u8 = closes[0];"))
    assert res.wasm is None and res.reject_kind == "compile"
    assert "mismatched types" in res.detail
    assert str(Path.home()) not in res.detail


def test_build_does_not_pass_the_callers_environment(monkeypatch):
    """源码检查之外再留一手：就算 env! 漏过去，也读不到数据库连接串。"""
    monkeypatch.setenv("QUANT_DATABASE_URL", "postgresql://secret")
    res = build.build(SEED + '\npub const LEAK: &str = env!("QUANT_DATABASE_URL");\n')
    assert res.reject_kind == "compile" and "secret" not in res.detail


def test_a_module_too_big_for_the_trader_is_rejected_here():
    """不在这里拦的话，要做完研究、上模拟盘那天才知道。"""
    limit = re.search(
        r"kWasmMax = 1 << (\d+);", (REPO / "libs/approval/src/approval.cpp").read_text()
    )
    assert check_wasm.MAX == 1 << int(limit[1])  # 两边各写了一份
    table = "\npub static T: [u64; 131072] = { let mut t = [1; 131072]; t[0] = 2; t };\n"
    res = build.build(SEED.replace("let latest = closes[0];", "let latest = closes[0] + T[closes[0].abs() as usize % 131072] as f64 * 1e-9;") + table)  # fmt: skip
    assert res.wasm is None and res.reject_kind == "wasm_check" and "最多 1048576" in res.detail


def test_missing_entry_is_the_strategys_fault():
    """源码自己编得过，但外壳要的 Entry 没有：是源码的问题，不能当成环境坏了抛异常。"""
    res = build.build("#![forbid(unsafe_code)]\npub fn f() {}\n")
    assert res.reject_kind == "compile" and "Entry" in res.detail
