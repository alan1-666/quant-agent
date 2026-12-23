#!/bin/bash
# 把 docs/perf 里 X1–X4 的基准全跑一遍，出一份 Markdown 表格。在 Linux 上跑出来的才作数。
#
#   bench/run.sh [输出目录]          默认 build/bench-results，约 5 分钟
#
# 可以设：
#   QUANT_BENCH_CPUS=2,3   两个线程各绑在哪个核（只有 Linux 有）。选两个不同的物理核
#   QUANT_BENCH_DIR=<目录>  换成自己录的大文件，文件名见 bench/common.hpp；默认用仓库里的小夹具
#   QUANT_BENCH_BARS_FROM   换了文件时，Uniswap 那份录制的 K 线起点（UTC 纳秒，整分钟）
#   QUANT_BENCH_REPEAT=3    每个基准重复几次，表里给中位数和最小、最大
#
# 这个脚本不改系统设置，只把现在的设置写进结果。想要稳的数字，先自己做这几件（要 root，重启后失效）：
#   关频率调节   cpupower frequency-set -g performance
#   关睿频       echo 1 > /sys/devices/system/cpu/intel_pstate/no_turbo      （Intel）
#   隔离两个核   内核启动参数加 isolcpus=2,3 nohz_full=2,3 rcu_nocbs=2,3，重启，再用上面的变量绑上去
#   停掉别的活   编译、录制、回测都先停
set -euo pipefail
cd "$(dirname "$0")/.."
out=$(mkdir -p "${1:-build/bench-results}" && cd "${1:-build/bench-results}" && pwd)
dir=${QUANT_BENCH_DIR:-apps/mdbench/test/fixtures}
repeat=${QUANT_BENCH_REPEAT:-3}

cmake --preset release >/dev/null 2>&1
cmake --build --preset release --target spsc_bench idle_bench book_bench json_bench mdbench | tail -1
bin=build/release
cxx=$(sed -n 's/^CMAKE_CXX_COMPILER:[A-Z]*=//p' $bin/CMakeCache.txt)

{
    echo "日期：$(date -u +%Y-%m-%dT%H:%MZ)"
    echo "提交：$(git rev-parse HEAD)$(git diff --quiet HEAD || echo '（有没提交的改动）')"
    echo "系统：$(uname -srm)"
    if [ "$(uname)" = Linux ]; then
        echo "CPU：$(lscpu | sed -n 's/^Model name: *//p')，$(nproc) 个逻辑核"
        cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null | sed 's/^/频率调节：/' ||
            echo "频率调节：读不到（虚拟机里常见）"
        echo "隔离的核：$(cat /sys/devices/system/cpu/isolated 2>/dev/null)"
    else
        echo "CPU：$(sysctl -n machdep.cpu.brand_string)，$(sysctl -n hw.ncpu) 核"
    fi
    echo "编译器：$("$cxx" --version | head -1)"
    echo "绑核：${QUANT_BENCH_CPUS:-没有}"
    echo "开始时的负载：$(uptime | sed 's/.*load average[s]*: //')"
} | tee "$out/env.txt"

for b in spsc idle book json; do
    echo "== $b" >&2
    # idle 每次要一分多钟，而且一次里面样本已经够多，只跑一遍
    n=$repeat; [ $b = idle ] && n=1
    $bin/bench/${b}_bench --benchmark_repetitions="$n" --benchmark_report_aggregates_only=false \
        --benchmark_out="$out/$b.json" --benchmark_out_format=json >/dev/null
done

echo "== mdbench" >&2
m="$bin/apps/mdbench/mdbench"
market() { # 场所 解析库
    extra=()
    [ "$1" = uniswap_v3_arb ] && extra=(--bars-from "${QUANT_BENCH_BARS_FROM:-1798049640000000000}")
    "$m" market --venue "$1" --refdata "$dir/refdata.json" --parser "$2" ${extra[@]+"${extra[@]}"} \
        --json "$dir/$1.rec" >"$out/mdbench-$1-$2.json"
}
market binance_um simdjson
market binance_um nlohmann
market hyperliquid simdjson
market hyperliquid nlohmann
market uniswap_v3_arb simdjson
for book in map vector ladder; do "$m" depth --book $book --json "$dir/depth.rec" >"$out/mdbench-depth-$book.json"; done
"$m" depth --parse-only --json "$dir/depth.rec" >"$out/mdbench-depth-只解析.json"
"$m" depth --parse-only --parser nlohmann --json "$dir/depth.rec" >"$out/mdbench-depth-只解析-nlohmann.json"

echo "结束时的负载：$(uptime | sed 's/.*load average[s]*: //')" | tee -a "$out/env.txt"

python3 - "$out" <<'PY'
import json, statistics, sys
from pathlib import Path

out = Path(sys.argv[1])
lines = ["# 基准结果", "", *(f"- {l}" for l in (out / "env.txt").read_text().splitlines())]


def num(v: float) -> str:
    return f"{v:,.0f}" if abs(v) >= 100 else f"{v:.3g}"


SKIP = {"family_index", "per_family_instance_index", "repetitions", "repetition_index", "threads",
        "iterations"}
UNIT = {"ns": 1, "us": 1e3, "ms": 1e6, "s": 1e9}
for name in ("spsc", "idle", "book", "json"):
    rows: dict[str, dict[str, list[float]]] = {}
    for b in json.loads((out / f"{name}.json").read_text())["benchmarks"]:
        if b.get("run_type") == "aggregate":
            continue
        if b.get("error_occurred"):
            raise SystemExit(f"{b['name']} 出错：{b['error_message']}")
        row = rows.setdefault(b["run_name"], {})
        row.setdefault("每轮纳秒", []).append(b["real_time"] * UNIT[b["time_unit"]])
        for k, v in b.items():
            if isinstance(v, (int, float)) and k not in SKIP | {"real_time", "cpu_time"}:
                row.setdefault(k, []).append(v)
    lines += ["", f"## {name}_bench", "", "中位数（最小–最大）", ""]
    # 各组基准的计数器不一样，一组一张表
    groups: dict[tuple[str, ...], list[str]] = {}
    for run, row in rows.items():
        groups.setdefault(tuple(row), []).append(run)
    for columns, runs in groups.items():
        lines += ["| | " + " | ".join(columns) + " |", "|---" * (len(columns) + 1) + "|"]
        for run in runs:
            cells = [f"{num(statistics.median(v))}（{num(min(v))}–{num(max(v))}）"
                     if len(v) > 1 else num(v[0]) for v in rows[run].values()]
            lines.append(f"| `{run}` | " + " | ".join(cells) + " |")
        lines.append("")

lines += ["## mdbench", "",
          "| | 帧数 | 每秒帧数（最慢–最快一轮） | 平均纳秒 | p50 | p99 | p99.9 | 最大 | 失败 | 摘要 |",
          "|---|---|---|---|---|---|---|---|---|---|"]
for f in sorted(out.glob("mdbench-*.json")):
    r = json.loads(f.read_text())
    lines.append(
        f"| {f.stem.removeprefix('mdbench-')} | {r['frames']} | {num(r['frames_per_second'])}"
        f"（{num(r['frames_per_second_slowest'])}–{num(r['frames_per_second_fastest'])}） | "
        + " | ".join(num(r[k]) for k in ("mean_ns", "p50_ns", "p99_ns", "p999_ns", "max_ns"))
        + f" | {r['failures']} | `{r['digest'][:12]}` |")
(out / "results.md").write_text("\n".join(lines) + "\n")
print(out / "results.md")
PY
