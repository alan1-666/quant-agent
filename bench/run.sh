#!/bin/bash
# 把 docs/perf 里 X1–X4 的基准全跑一遍，出一份 Markdown 表格。在 Linux 上跑出来的才作数。
#
#   bench/run.sh [输出目录]          默认 build/bench-results，约 6 分钟
#
# 可以设：
#   CXX=clang++            用哪个编译器，默认 clang++。换编译器要先删掉 build/release
#   QUANT_BENCH_CPUS=2,3   绑核（只有 Linux 有）。X1、X2 的两个线程各绑一个，其余单线程的都绑在后一个上。
#                          选两个不同的物理核
#   QUANT_BENCH_DIR=<目录>  换成自己录的大文件，文件名见 bench/common.hpp；默认用仓库里的小夹具
#   QUANT_BENCH_BARS_FROM   换了文件时，Uniswap 那份录制的 K 线起点（UTC 纳秒，整分钟）
#   QUANT_BENCH_REPEAT=3    每个基准重复几次，表里给中位数和最小、最大
#
# 合成全市场那一行用录制的开头 30 秒，把品种复制到 834 个左右（2026-12-24 正在交易的永续就是这么多）。
# 仓库里的夹具只有几秒，装快照占了大半，看不出增量的吞吐。要看吞吐，先用 depth_record 录几分钟，
# 再用 QUANT_BENCH_DIR 指过去。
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

export CXX=${CXX:-clang++}
# 平时不刷屏，出错就把整份输出打出来：第一次在新机器上跑，多半停在这里
if ! { cmake --preset release &&
    cmake --build --preset release --target spsc_bench idle_bench book_bench json_bench mdbench; } \
    >"$out/build.log" 2>&1; then
    cat "$out/build.log" >&2
    exit 1
fi
bin=build/release
cxx=$(sed -n 's/^CMAKE_CXX_COMPILER:[A-Z]*=//p' $bin/CMakeCache.txt)

# X1、X2 自己把两个线程分开绑。其余的都是单线程，整个绑到一个核上：
# 用 isolcpus 空出来的核，不主动绑就永远轮不到
pin=()
[ "$(uname)" = Linux ] && [ -n "${QUANT_BENCH_CPUS:-}" ] && pin=(taskset -c "${QUANT_BENCH_CPUS#*,}")
one_core() { ${pin[@]+"${pin[@]}"} "$@"; }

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
    run=one_core; case $b in spsc | idle) run= ;; esac
    $run $bin/bench/${b}_bench --benchmark_repetitions="$repeat" \
        --benchmark_report_aggregates_only=false \
        --benchmark_out="$out/$b.json" --benchmark_out_format=json >/dev/null
done

echo "== mdbench" >&2
m="one_core $bin/apps/mdbench/mdbench"
market() { # 场所 解析库
    extra=()
    [ "$1" = uniswap_v3_arb ] && extra=(--bars-from "${QUANT_BENCH_BARS_FROM:-1798049640000000000}")
    $m market --venue "$1" --refdata "$dir/refdata.json" --parser "$2" ${extra[@]+"${extra[@]}"} \
        --json "$dir/$1.rec" >"$out/mdbench-$1-$2.json"
}
market binance_um simdjson
market binance_um nlohmann
market hyperliquid simdjson
market hyperliquid nlohmann
market uniswap_v3_arb simdjson
for book in map vector ladder; do $m depth --book $book --json "$dir/depth.rec" >"$out/mdbench-depth-$book.json"; done
$m depth --parse-only --json "$dir/depth.rec" >"$out/mdbench-depth-只解析.json"
$m depth --parse-only --parser nlohmann --json "$dir/depth.rec" >"$out/mdbench-depth-只解析-nlohmann.json"
# 合成的全市场。同一段录制不复制也跑一遍，两边差的才是品种多了的影响。
# 按下标的盘口不跑：八百多个品种要占几十 GB，见 docs/perf/x3-book.md
symbols=$(python3 -c 'import json, sys; print(json.load(open(sys.argv[1]))["notes"][0].split()[0])' \
    "$out/mdbench-depth-map.json")
for copies in 1 $((834 / symbols)); do
    name="$out/mdbench-全市场-$((symbols * copies))个品种"
    synthetic="$m depth --seconds 30 --clone $copies --rounds 5 --json"
    for book in map vector; do $synthetic --book $book "$dir/depth.rec" >"$name-$book.json"; done
    $synthetic --parse-only "$dir/depth.rec" >"$name-只解析.json"
done

echo "结束时的负载：$(uptime | sed 's/.*load average[s]*: //')" | tee -a "$out/env.txt"

python3 - "$out" <<'PY'
import json, statistics, sys
from pathlib import Path

out = Path(sys.argv[1])
lines = ["# 基准结果", "", *(f"- {l}" for l in (out / "env.txt").read_text().splitlines())]


def num(v: float) -> str:
    return f"{v:,.0f}" if abs(v) >= 100 else f"{v:.3g}"


problems: list[str] = []  # 没量成的也写进表里，别的照样出；最后退出码是 1
SKIP = {"family_index", "per_family_instance_index", "repetitions", "repetition_index", "threads",
        "iterations"}
UNIT = {"ns": 1, "us": 1e3, "ms": 1e6, "s": 1e9}
for name in ("spsc", "idle", "book", "json"):
    rows: dict[str, dict[str, list[float]]] = {}
    for b in json.loads((out / f"{name}.json").read_text())["benchmarks"]:
        if b.get("run_type") == "aggregate":
            continue
        if b.get("error_occurred"):
            problems.append(f"`{b['run_name']}`：{b['error_message']}")
            continue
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
    label = f.stem.removeprefix("mdbench-")
    if r["failures"]:
        problems.append(f"{label}：失败 {r['failures']} 帧，{r['first_error']}。它的速度不能和别的比")
    lines.append(
        f"| {label} | {r['frames']} | {num(r['frames_per_second'])}"
        f"（{num(r['frames_per_second_slowest'])}–{num(r['frames_per_second_fastest'])}） | "
        + " | ".join(num(r[k]) for k in ("mean_ns", "p50_ns", "p99_ns", "p999_ns", "max_ns"))
        + f" | {r['failures']} | `{r['digest'][:12]}` |")
problems = list(dict.fromkeys(problems))  # 每次重复都报一遍，留一条
if problems:
    lines += ["", "## 没量成的", "", *(f"- {p}" for p in problems)]
(out / "results.md").write_text("\n".join(lines) + "\n")
print(out / "results.md")
if problems:
    raise SystemExit("有没量成的：\n" + "\n".join(problems))
PY
