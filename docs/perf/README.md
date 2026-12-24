# 性能记录

> **这里的数字目前都是在 Mac 上跑的，只用来比较方案，不作数；要在 Linux 上重测。**

| 页 | 问什么 | 一句话答案 |
|---|---|---|
| [0001](0001-backtest-baseline.md)、[0002](0002-backtest-call-overhead.md) | 回测多快 | 三年 1 分钟线约 0.28 秒 |
| [x1-spsc](x1-spsc.md) | 线程之间传消息用什么队列 | 自己写的无锁环形队列，单跳约 65 纳秒；加锁的会睡过去，几微秒到一百多微秒 |
| [x2-idle](x2-idle.md) | 没消息时干等还是睡 | 退避：空闲几乎不占 CPU，代价是晚零点几到 1.5 毫秒 |
| [x3-book](x3-book.md) | 盘口用什么数据结构 | 取前几十档用有序数组；真实行情里它更新比 `std::map` 慢。按下标的数组会被一张离谱的远价单撑爆 |
| [x4-json](x4-json.md) | JSON 解析库 | simdjson 快 7 到 16 倍，主要差在内存分配 |
| [x5-zero-alloc](x5-zero-alloc.md) | 核心线程的热路径还分不分配内存 | 改之前 60 分钟 2940 次，现在 0 次。平均只从 2.4 降到 2.2 微秒，价值在少了一个说不准的来源 |
| [x6-order-channel](x6-order-channel.md) | REST 和 WebSocket 下单哪个快 | **没有跑**，要测试网的 Key。只有方案和工具 |

## 怎么跑

```
bench/run.sh                                   # X1–X4 全部，约 6 分钟，结果在 build/bench-results/results.md
QUANT_BENCH_CPUS=2,3 bench/run.sh out/linux    # Linux：绑核
QUANT_BENCH_DIR=<录制目录> bench/run.sh         # 换成自己录的大文件
```

- 用 `clang++` 编，换编译器设 `CXX`，并先删掉 `build/release`。配置或编译失败，原因会整份打出来。
- 绑核时，X1、X2 的两个线程各绑一个；X3、X4 和 `mdbench` 都是单线程，用 `taskset` 绑在后一个上。
- 有一项没量成的话，别的照样出表，没量成的单列一节写明原因，退出码是 1。
- 合成的全市场也在里面：取录制开头 30 秒，把品种复制到 834 个左右。**仓库里的夹具只有 6 秒，三个品种装快照就占了大半，这几行只能证明跑得通。** 要看吞吐，先自己录几分钟：

```
cp -r apps/mdbench/test/fixtures <录制目录>         # 别的几份先用夹具的
build/release/apps/mdbench/depth_record --out <录制目录> --symbols BTCUSDT,ETHUSDT,SOLUSDT,DOGEUSDT --minutes 5
mv <录制目录>/depth-*.rec <录制目录>/depth.rec      # 跨了整点会有两个文件，换个时间录
```

  三家的原始帧也想换成大的，从 trader 的录制目录拷过来，改成夹具里的名字。Uniswap 那份还要设 `QUANT_BENCH_BARS_FROM`，见脚本开头。

单独看一项：`build/release/bench/spsc_bench --benchmark_filter=RoundTrip`。

线上某个小时解析出错，用那份文件复现：

```
mdbench market --venue binance_um --refdata <refdata.json> raw-….rec
```

## 在 Linux 上要先做什么

脚本不改系统设置，只把当时的设置写进结果。下面几条要自己做，都要 root，重启后失效。

| 做什么 | 为什么 |
|---|---|
| 频率调节设成 performance，关睿频 | 频率会随负载和温度变，前后两次跑出来的不能比 |
| 用 `isolcpus`、`nohz_full` 空出两个物理核，再用 `QUANT_BENCH_CPUS` 绑上去 | 系统会把线程换下去、换到别的核上，尾巴里多出来的几微秒是它，不是代码 |
| 两个核选在同一颗 CPU 上，不要选同一个物理核的两个超线程 | 超线程共用一级缓存，传一条缓存行几乎不花时间，量到的不是想量的 |
| 停掉编译、录制、回测 | 抢内存带宽和末级缓存 |

云主机上频率和邻居都管不了，看看趋势可以，绝对值别信。

## 写记录的规矩

- 开头写机器、日期、提交、负载。
- 只写真的跑出来的数字。推出来的要说明是推的。
- 至少重复 3 次，给中位数和最小、最大。
- 平均值从「中间不看表」的那几轮来，分位数从「每次都看表」的那几轮来，不混用。
- 解释不了的写「解释不了」。能做对照实验的就做，X1 里「为什么挤在一起反而快」就是这样查清的。
