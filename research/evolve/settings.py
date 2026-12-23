"""配置文件和提示词。"""

import hashlib
import re
import tomllib
from dataclasses import dataclass
from decimal import Decimal
from pathlib import Path

from research.evolve.evaluator import MIN_TIMEOUT_S
from research.evolve.proxy import Price
from research.gates.evaluate import rules
from research.mcp_server.server import REPO

HERE = Path(__file__).parent
SKILL = REPO / "agent/skills/strategy-research/SKILL.md"
NUMBERS = {"iterations", "workers", "islands", "eval_timeout_s"}
PRICES = {"input_usd_per_mtok", "output_usd_per_mtok"}
MODEL_KEYS = {"name", "weight", "temperature", "max_tokens"} | PRICES


@dataclass(frozen=True)
class Settings:
    run: str
    seed: Path
    iterations: int
    workers: int
    islands: int
    eval_timeout_s: int
    models: list[dict]
    text: str  # 配置文件原文，存档用

    @property
    def prices(self) -> dict[str, Price]:
        return {
            m["name"]: Price(Decimal(m["input_usd_per_mtok"]), Decimal(m["output_usd_per_mtok"]))
            for m in self.models
        }


def load(path: Path) -> Settings:
    """多写、少写、写错名字的都报错：单价的键拼错了，不能当成没有单价继续跑。"""
    text = path.read_text()
    raw = tomllib.loads(text, parse_float=Decimal)
    models = raw.pop("models", [])
    if not models:
        raise ValueError(f"{path} 里没有配置模型（[[models]]）")
    if set(raw) != NUMBERS | {"run", "seed"}:
        raise ValueError(f"{path} 的配置项不对，多了或少了：{sorted(set(raw) ^ (NUMBERS | {'run', 'seed'}))}")  # fmt: skip
    if not re.fullmatch(r"[A-Za-z0-9_-]{1,64}", raw["run"]):
        raise ValueError(f"run 只能用字母、数字、- 和 _：{raw['run']!r}")
    for k in NUMBERS:
        if type(raw[k]) is not int or raw[k] <= 0:
            raise ValueError(f"{k} 要是正整数：{raw[k]!r}")
    if raw["eval_timeout_s"] < MIN_TIMEOUT_S:
        raise ValueError(
            f"eval_timeout_s 至少 {MIN_TIMEOUT_S}：编译和回测自己的时限要先到，结果才能入库"
        )
    for m in models:
        name = m.get("name")
        if missing := PRICES - set(m):
            raise ValueError(f"模型 {name!r} 没有单价：{'、'.join(sorted(missing))}。不知道价格就管不住预算")  # fmt: skip
        if set(m) != MODEL_KEYS:
            raise ValueError(
                f"模型 {name!r} 的配置项不对，多了或少了：{sorted(set(m) ^ MODEL_KEYS)}"
            )
        # 0 也不行：多半是模板没填，而记成 0 元的话预算永远用不完
        if any(isinstance(m[k], bool | str) or not Decimal(m[k]).is_finite() or m[k] <= 0 for k in PRICES):  # fmt: skip
            raise ValueError(f"模型 {name!r} 的单价要是大于 0 的数")
        if type(m["max_tokens"]) is not int or m["max_tokens"] <= 0:
            raise ValueError(f"模型 {name!r} 的 max_tokens 要是正整数")
    if len({m["name"] for m in models}) != len(models):
        raise ValueError("模型名重复，分不清用哪个单价")
    seed = REPO / raw.pop("seed")
    return Settings(**raw, seed=seed, models=models, text=text)


def skill_section(title: str) -> str:
    """技能文档里的一节。策略的写法只在那里写一份，这里引用。"""
    m = re.search(rf"^## {re.escape(title)}\n(.*?)(?=^## |\Z)", SKILL.read_text(), re.M | re.S)
    if m is None:
        raise ValueError(f"{SKILL.name} 里没有「{title}」这一节")
    return m[1].strip()


def system_prompt() -> str:
    text = (HERE / "prompt.md").read_text()
    for k in ("param_penalty", "min_fills"):
        text = text.replace("{{" + k + "}}", str(rules()[k]))
    return text.replace("{{怎么写策略}}", skill_section("怎么写策略"))


def version(prompt: str) -> str:
    return hashlib.sha256(prompt.encode()).hexdigest()[:12]
