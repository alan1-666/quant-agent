import importlib.util
import os
from decimal import Decimal
from types import SimpleNamespace

import pytest

from research.evolve import settings
from research.evolve.run import (
    MAX_ENV_ERRORS,
    Bookkeeper,
    Progress,
    checkpoints,
    prune,
    strip_tests,
    upstream,
)
from research.gates import params
from research.mcp_server.server import REPO
from research.registry import srccheck

SEED = (REPO / "strategies/seed/src/lib.rs").read_text()
GOOD = """
run = "a"
seed = "strategies/seed/src/lib.rs"
iterations = 5
workers = 2
islands = 1
eval_timeout_s = 960
[[models]]
name = "m"
weight = 1
temperature = 0.5
max_tokens = 100
input_usd_per_mtok = 0.15
output_usd_per_mtok = 0.6
"""


def load(tmp_path, text):
    f = tmp_path / "c.toml"
    f.write_text(text)
    return settings.load(f)


def test_prices_are_exact_decimals(tmp_path):
    p = load(tmp_path, GOOD).prices["m"]
    assert (p.input, p.output) == (Decimal("0.15"), Decimal("0.6"))


@pytest.mark.parametrize(
    "old, new, word",
    [
        ("input_usd_per_mtok = 0.15\n", "", "没有单价：input_usd_per_mtok"),
        ("output_usd_per_mtok = 0.6\n", "output_usd_per_mtokk = 0.6\n", "没有单价：output_usd_per_mtok"),
        ("= 0.15", "= -1", "大于 0"),
        ("= 0.15", "= 0.0", "大于 0"),
        ("= 0.6", "= 0", "大于 0"),
        ("= 0.15", "= nan", "大于 0"),
        ("= 0.15", '= "0.15"', "大于 0"),
        ("= 0.15", "= true", "大于 0"),
        ("max_tokens = 100", "max_tokens = 0", "max_tokens"),
        ("workers = 2", "workers = 0", "workers"),
        ("workers = 2", "", "workers"),
        ("workers = 2", "workers = 2\nwokers = 3", "wokers"),
        ('run = "a"', 'run = "../a"', "run"),
        ("eval_timeout_s = 960", "eval_timeout_s = 900", "编译"),
        (GOOD[GOOD.index("[[models]]") :], "", "没有配置模型"),
        ("[[models]]", GOOD[GOOD.index("[[models]]") :] + "[[models]]", "重复"),
    ],
)  # fmt: skip
def test_a_wrong_config_is_refused(tmp_path, old, new, word):
    assert old in GOOD
    with pytest.raises(ValueError, match=word):
        load(tmp_path, GOOD.replace(old, new, 1))


def test_the_shipped_config_only_lacks_models(tmp_path):
    text = (settings.HERE / "config.toml").read_text()
    with pytest.raises(ValueError, match="没有配置模型"):
        load(tmp_path, text)
    # 照模板去掉注释、忘了填单价，不能启动；填上就行
    head, template = text.split("# [[models]]")
    filled = f"{head}[[models]]{template.replace(chr(10) + '# ', chr(10))}"
    with pytest.raises(ValueError, match="单价要是大于 0 的数"):
        load(tmp_path, filled)
    assert load(tmp_path, filled.replace("_mtok = 0.0", "_mtok = 0.5")).seed.exists()


def test_the_prompt_quotes_the_skill_and_hides_the_lockbox():
    text = settings.system_prompt()
    assert "{{" not in text and "锁箱" not in text
    skill = settings.SKILL.read_text()
    how = skill[skill.index("## 怎么写策略\n") : skill.index("\n## 怎么下结论")].split("\n", 1)[1]
    assert how.strip() in text
    with pytest.raises(ValueError, match="没有「没有的节」"):
        settings.skill_section("没有的节")


# ---- 种子


def test_the_seed_without_its_tests_is_the_same_strategy():
    short = strip_tests(SEED)
    assert len(short) < len(SEED) / 2 and "#[cfg(test)]" not in short and short.endswith("}\n}\n")
    assert SEED.startswith(short) and srccheck.check(short) == []
    assert params.find(short) == params.find(SEED) and params.loose_numbers(short) == []


@pytest.mark.skipif(importlib.util.find_spec("openevolve") is None, reason="需要 uv sync --group evolve")  # fmt: skip
def test_only_the_marked_parts_of_the_seed_can_change():
    from openevolve.utils.code_utils import enforce_evolve_blocks, parse_evolve_blocks

    assert len(parse_evolve_blocks(SEED)) == 4
    inside = {"LOOKBACK: usize = 168": "LOOKBACK: usize = 24", "bar_minutes: 60": "bar_minutes: 15",
              "pub struct Momentum;": "pub struct Momentum { n: usize }", "let latest = closes[0];": "let latest = 1.0;",
              "时间序列动量": "别的想法"}  # fmt: skip
    outside = {"#![forbid(unsafe_code)]": "", "pub type Entry = Momentum;": "pub type Entry = X;",
               "const BTCUSDT: InstrumentId = 1;": "const BTCUSDT: InstrumentId = 2;", "instruments: vec![BTCUSDT]": "instruments: vec![2]",
               "fn on_bar(&mut self": "fn on_bar(&self"}  # fmt: skip
    for old, new in inside.items():
        changed = SEED.replace(old, new, 1)
        assert changed != SEED and enforce_evolve_blocks(SEED, changed) == changed
    for old, new in outside.items():
        changed = SEED.replace(old, new, 1)
        assert changed != SEED and enforce_evolve_blocks(SEED, changed) == SEED


# ---- 存档


def test_the_newest_complete_checkpoint_wins(tmp_path):
    for n, (at, text) in {7: (300, "{}"), 8: (200, "{}"), 9: (400, '{"id'), 5: (100, "{}")}.items():
        d = tmp_path / f"checkpoints/checkpoint_{n}"
        d.mkdir(parents=True)
        (d / "best_program_info.json").write_text(text)
        os.utime(d / "best_program_info.json", (at, at))
    (tmp_path / "checkpoints/checkpoint_10").mkdir()  # 刚开始写就被强杀
    assert [d.name for d in checkpoints(tmp_path)] == ["checkpoint_7", "checkpoint_8", "checkpoint_5"]  # fmt: skip
    prune(tmp_path, 2)
    left = {d.name for d in (tmp_path / "checkpoints").iterdir()}
    assert left == {"checkpoint_7", "checkpoint_8"}


# ---- 做完了几次


def test_progress_counts_what_was_finished_not_what_was_numbered(tmp_path):
    made, failed = tmp_path / "trace.jsonl", tmp_path / "trace_failures.jsonl"
    made.write_text('{"iteration": 5, "child_id": "a"}\n{"iteration": 30, "chi')  # 写到一半被强杀
    failed.write_text(
        '{"iteration": 2, "error": "没给出改动", "token_usage": {"total_tokens": 9}}\n'
        '{"iteration": 3, "error": "process pool was terminated"}\n'
        '{"iteration": 4, "error": "LLM generation failed", "token_usage": null}\n'
    )
    p = Progress(tmp_path)
    assert (p.update(), p.made) == (2, 1) and p.update() == 2
    with open(made, "a") as f:
        f.write('{"iteration": 6, "child_id": "b"}\n')
    assert (p.update(), p.made) == (3, 2) and Progress(tmp_path).update() == 3


# ---- 停下来的条件


def test_the_key_does_not_stay_in_the_environment(monkeypatch):
    monkeypatch.setenv("QUANT_LLM_BASE_URL", "https://x/v1")
    monkeypatch.setenv("QUANT_LLM_API_KEY", "k")
    assert upstream() == ("https://x/v1", "k")
    assert "QUANT_LLM_API_KEY" not in os.environ  # 后面拉起的进程都看不到
    with pytest.raises(ValueError, match="没有设置环境变量 QUANT_LLM_BASE_URL"):
        upstream()


def test_a_broken_machine_stops_the_run_but_bad_candidates_do_not():
    books = Bookkeeper("用不到", "t", {})

    def admit(failure):
        ours = SimpleNamespace(metrics={"failure": failure}, metadata={})
        assert books.admit(None, ours, 0) == (failure != "env")  # 环境出的错不进种群

    for _ in range(MAX_ENV_ERRORS * 2):
        admit("compile")
        admit("env")
    assert not books.fatal
    for _ in range(MAX_ENV_ERRORS):
        admit("env")
    assert "评估环境连续出错" in books.fatal
