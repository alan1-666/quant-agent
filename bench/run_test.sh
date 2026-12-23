#!/bin/bash
# bench/run.sh 的测试。把它拷到临时目录里跑，编译、基准程序、系统命令全换成假的：
# 真跑一遍要好几分钟，这里只看它叫了谁、怎么绑核、出错时说不说原因。
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
export CALLS="$t/calls"

fail() { echo "没通过：$*" >&2; exit 1; }
has() { grep -qF -- "$2" "$1" || { cat "$1" >&2; fail "$1 里没有「$2」"; }; }
fake() { # 路径，内容从标准输入来
    mkdir -p "$(dirname "$1")"
    { echo '#!/bin/bash'; cat; } >"$1"
    chmod +x "$1"
}

mkdir -p "$t/repo/bench" "$t/repo/build/release"
cp "$here/run.sh" "$t/repo/bench/"
echo "CMAKE_CXX_COMPILER:FILEPATH=true" >"$t/repo/build/release/CMakeCache.txt"
fake "$t/bin/cmake" <<'SH'
echo "cmake CXX=$CXX $*" >>"$CALLS"
if [ "$1" = --build ]; then
    [ -z "${BREAK_BUILD:-}" ] || { echo "a.cpp:12:3: error: 写错了"; echo "ninja: build stopped"; exit 1; }
else
    [ -z "${BREAK_CONFIGURE:-}" ] || { echo "CMake Error: 找不到编译器" >&2; exit 1; }
fi
SH
fake "$t/bin/uname" <<'SH'
[ $# = 0 ] && echo Linux || echo "Linux 6 x86_64"
SH
fake "$t/bin/git" <<<'echo 0123abc'
fake "$t/bin/lscpu" <<<'echo "Model name: 假的"'
fake "$t/bin/nproc" <<<'echo 4'
fake "$t/bin/taskset" <<'SH'
[ "$1" = -c ] && [ -n "$2" ] || { echo "taskset 参数不对" >&2; exit 1; }
export PINNED=$2; shift 2; exec "$@"
SH
for b in spsc idle book json; do
    fake "$t/repo/build/release/bench/${b}_bench" <<'SH'
echo "$(basename "$0") 绑在=${PINNED:-没有} $*" >>"$CALLS"
for a in "$@"; do case $a in --benchmark_out=*) out=${a#*=} ;; esac; done
[ -z "${BREAK_BENCH:-}" ] || broken='{"name":"y","run_name":"y","run_type":"iteration","error_occurred":true,"error_message":"装不下"},'
echo '{"benchmarks":['"${broken:-}"'
 {"name":"x","run_name":"x","run_type":"iteration","real_time":1,"cpu_time":1,"time_unit":"ns","v":5},
 {"name":"x","run_name":"x","run_type":"iteration","real_time":3,"cpu_time":1,"time_unit":"ns","v":7},
 {"name":"x","run_name":"x","run_type":"iteration","real_time":2,"cpu_time":1,"time_unit":"ns","v":6}]}' >"$out"
SH
done
fake "$t/repo/build/release/apps/mdbench/mdbench" <<'SH'
echo "mdbench 绑在=${PINNED:-没有} $*" >>"$CALLS"
echo '{"frames":1,"failures":'"${BREAK_BENCH:-0}"',"first_error":"太宽","frames_per_second":1,"frames_per_second_slowest":1,"frames_per_second_fastest":1,
 "mean_ns":1,"p50_ns":1,"p99_ns":1,"p999_ns":1,"max_ns":1,"digest":"d","notes":["6 个品种，最后同步着的 6 个"]}'
SH

run() { : >"$CALLS"; (cd "$t" && env -u CXX -u QUANT_BENCH_DIR -u QUANT_BENCH_REPEAT PATH="$t/bin:$PATH" "$@" bash repo/bench/run.sh "$t/out") >"$t/log" 2>&1; }

# 配置或编译失败：要停下，还要让人看到原因
run env BREAK_CONFIGURE=1 && fail "配置失败了还往下跑"
has "$t/log" "CMake Error: 找不到编译器"
run env BREAK_BUILD=1 && fail "编译失败了还往下跑"
has "$t/log" "a.cpp:12:3: error: 写错了"

# 正常跑：单线程的绑在后一个核上，X1、X2 自己绑
run env QUANT_BENCH_CPUS=2,3 || { cat "$t/log" >&2; fail "正常情况跑不完"; }
has "$CALLS" "cmake CXX=clang++ --preset release"
for b in spsc_bench idle_bench; do has "$CALLS" "$b 绑在=没有 --benchmark_repetitions=3"; done
for b in book_bench json_bench; do has "$CALLS" "$b 绑在=3 --benchmark_repetitions=3"; done
! grep -q "mdbench 绑在=没有" "$CALLS" || fail "有的 mdbench 没绑核"
has "$CALLS" "depth --seconds 30 --clone 1 "   # 6 个品种，不复制
has "$CALLS" "depth --seconds 30 --clone 139 " # 复制到 834 个
has "$t/out/results.md" "全市场-834个品种-map"
has "$t/out/results.md" "| \`x\` | 2（1–3） | 6（5–7） |" # 中位数（最小–最大）

# 不要求绑核就都不绑
run env -u QUANT_BENCH_CPUS || { cat "$t/log" >&2; fail "不绑核时跑不完"; }
! grep -q "绑在=3" "$CALLS" || fail "没要求也绑了核"

# 有没量成的：别的照样出表，没量成的写明原因，退出码不是 0
run env BREAK_BENCH=1 && fail "有没量成的，退出码还是 0"
has "$t/out/results.md" "| \`x\` | 2（1–3） |"
has "$t/out/results.md" "- \`y\`：装不下"
has "$t/out/results.md" "- depth-map：失败 1 帧，太宽"
has "$t/log" "有没量成的"
echo 通过
