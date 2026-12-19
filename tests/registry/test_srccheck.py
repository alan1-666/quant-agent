from pathlib import Path

import pytest

from research.registry import srccheck

SEED = Path(__file__).parents[2] / "strategies/seed/src/lib.rs"


def test_seed_strategy_passes():
    assert srccheck.check(SEED.read_text()) == []


def test_similar_looking_words_pass():
    assert srccheck.check("#![forbid(unsafe_code)]\n// includes the environment, modulo 3\nfn f() {}") == []  # fmt: skip


@pytest.mark.parametrize(
    ("snippet", "word"),
    [
        ('const K: &str = include_str!("/home/quant/.env");', "include_str"),
        ('const K: &[u8] = include_bytes!("../../data/lockbox.bin");', "include_bytes"),
        ('include!("/etc/passwd");', "include"),
        ('const K: &str = env!("QUANT_DATABASE_URL");', "env"),
        ('const K: Option<&str> = option_env!("HOME");', "option_env"),
        ('#[path = "/etc/passwd"]\nmod x;', "mod"),
        ("mod x\n;", "mod"),
        ("mod x /* */ ;", "mod"),
        ('macro_rules! m { ($a:ident) => { $a!("/etc/passwd") } }', "macro_rules"),
        ('#[cfg_attr(all(), path = "/etc/passwd")]', "cfg_attr"),
        ("fn f() { unsafe { core::hint::unreachable_unchecked() } }", "unsafe"),
        ('extern "C" { fn now() -> u64; }', "extern"),
        ("extern crate alloc;", "extern"),
        ('fn f() { core::arch::asm!("nop"); }', "asm"),
        ("#[no_mangle]\npub fn qs_on_bar() {}", "no_mangle"),
        ("// 注释里也不行：include_str", "include_str"),
        ('const S: &str = "r#mod";', "mod"),
    ],
)
def test_banned_constructs_are_rejected(snippet, word):
    problems = srccheck.check("#![forbid(unsafe_code)]\n" + snippet)
    assert problems and all("第 " in p for p in problems)
    assert any(f"`{word}`" in p for p in problems)


def test_inline_module_passes():
    assert srccheck.check("#[cfg(test)]\nmod tests {\n    fn t() {}\n}") == []


def test_reports_the_line_number():
    assert srccheck.check("fn a() {}\nfn b() {}\nmod c;")[0].startswith("第 3 行")


def test_oversized_source_is_rejected():
    assert srccheck.check("// " + "x" * srccheck.MAX_BYTES) == [
        f"源码超过 {srccheck.MAX_BYTES} 字节"
    ]
