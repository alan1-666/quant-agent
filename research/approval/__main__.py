"""python -m research.approval keygen
python -m research.approval approve 候选 --stage LIVE_SMALL --account 7 --capital 500 [--leverage 1] [--days 90]
python -m research.approval retire 候选 --why 原因

只在开发机上由人跑：要在终端里手输确认文字和口令，不接受管道和环境变量。
"""

import argparse
import getpass
import sys
from decimal import Decimal, InvalidOperation
from pathlib import Path

from research.approval import keys
from research.approval.approve import Refused, approve
from research.mcp_server.server import Config
from research.registry import store


def fixed(places: int):
    """十进制文字转成整数，不经过浮点。小数位多了就报错，不四舍五入。"""

    def parse(text: str) -> int:
        try:
            v = Decimal(text).scaleb(places)
            if v != v.to_integral_value() or not 0 < v < 2**63:
                raise ValueError
        except (InvalidOperation, ValueError):
            raise argparse.ArgumentTypeError(f"要是正数，最多 {places} 位小数：{text}") from None
        return int(v)

    return parse


def main() -> None:
    parser = argparse.ArgumentParser(prog="python -m research.approval")
    sub = parser.add_subparsers(dest="cmd", required=True)
    parser.add_argument("--key", type=Path, default=keys.DEFAULT_KEY, help="私钥文件")
    sub.add_parser("keygen")
    a = sub.add_parser("approve")
    a.add_argument("candidate", type=int)
    a.add_argument("--stage", required=True, choices=store.LIVE_STAGES)
    a.add_argument("--account", type=int, required=True)
    a.add_argument("--capital", type=fixed(8), required=True, help="资金上限，美元")
    a.add_argument("--leverage", type=fixed(4), default=10_000, help="杠杆上限，默认 1")
    a.add_argument("--days", type=int, default=90, help="签名多少天后过期")
    r = sub.add_parser("retire")
    r.add_argument("candidate", type=int)
    r.add_argument("--why", required=True)
    args = parser.parse_args()
    if not sys.stdin.isatty():
        sys.exit("要在终端里由人来跑")

    try:
        if args.cmd == "keygen":
            passphrase = getpass.getpass("新口令：")
            if getpass.getpass("再输一遍：") != passphrase:
                raise ValueError("两次输入不一样")
            public = keys.generate(args.key, passphrase)
            print(
                f"私钥 {args.key}\n公钥编号 {keys.key_id(public)}\n公钥（写进交易机的配置）{public}"
            )
            return
        cfg, who = Config.from_env(), getpass.getuser()
        with store.connect(cfg.database_url) as conn:
            if args.cmd == "retire":
                store.retire(conn, args.candidate, who=who, why=args.why)
                return
            approve(
                cfg, conn, args.candidate, stage=args.stage, account_id=args.account, capital=args.capital,
                leverage_bp=args.leverage, days=args.days, who=who,
                sign=lambda payload: keys.sign(keys.load(args.key, getpass.getpass("私钥口令：")), payload),
            )  # fmt: skip
    except (Refused, ValueError, OSError) as e:
        sys.exit(f"没有批准：{e}" if args.cmd == "approve" else str(e))


if __name__ == "__main__":
    main()
