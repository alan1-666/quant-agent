// EVOLVE-BLOCK-START 想法。改了规则，这里要一起改
//! 种子策略：时间序列动量，按波动率调仓位。
//!
//! 想法：过去一周涨了就做多，跌了就做空（趋势会延续一段时间）；
//! 行情越颠簸仓位越小，让每天承担的波动大致恒定。
//!
//! 这是手写的起点，用来跑通整条链路，不指望它赚钱。
// EVOLVE-BLOCK-END
#![forbid(unsafe_code)]

use quant_sdk::{math, Context, InstrumentId, Spec, Strategy, Targets};

/// 外壳 crate 导出的就是这个类型。换策略时改这一行。
pub type Entry = Momentum;

const BTCUSDT: InstrumentId = 1;

// EVOLVE-BLOCK-START 参数、状态和辅助函数
const LOOKBACK: usize = 168; // 一周的小时线
const BARS_PER_DAY: f64 = 24.0; // 固定：一天 24 根小时线
const TARGET_DAILY_VOL: f64 = 0.02; // 希望每天的波动在 2% 左右

#[derive(Default)]
pub struct Momentum;
// EVOLVE-BLOCK-END

impl Strategy for Momentum {
    fn spec(&self) -> Spec {
        Spec {
            instruments: vec![BTCUSDT],
            // EVOLVE-BLOCK-START 周期和预热
            bar_minutes: 60,
            warmup_bars: LOOKBACK as u32,
            // EVOLVE-BLOCK-END
        }
    }

    fn on_bar(&mut self, ctx: &Context, out: &mut Targets) {
        // EVOLVE-BLOCK-START 规则
        let closes: Vec<f64> = ctx.bars(BTCUSDT).closes().collect(); // 最新的在前
        let latest = closes[0];
        let oldest = closes[LOOKBACK - 1];

        // 每小时的对数收益率
        let returns: Vec<f64> = closes.windows(2).map(|w| math::ln(w[0] / w[1])).collect();
        let daily_vol = math::stddev(&returns) * math::sqrt(BARS_PER_DAY);
        if !daily_vol.is_finite() || daily_vol <= 0.0 || oldest <= 0.0 {
            out.set(BTCUSDT, 0.0); // 价格没动过或数据不对，不持仓
            return;
        }

        let direction = if latest > oldest {
            1.0
        } else if latest < oldest {
            -1.0
        } else {
            0.0
        };
        let size = (TARGET_DAILY_VOL / daily_vol).min(1.0);
        out.set(BTCUSDT, direction * size);
        // EVOLVE-BLOCK-END
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use quant_sdk::abi::{decode_output, encode_input, BarInput};
    use quant_sdk::host::Host;

    const HOUR_NS: i64 = 3_600_000_000_000;

    /// 喂 `closes.len()` 根小时线，返回最后一次的目标仓位。每小时只发最后一分钟那根 1 分钟线就够合成。
    fn run(closes: &[f64]) -> Option<f64> {
        let mut host = Host::<Momentum>::new();
        let mut last = None;
        for (i, &close) in closes.iter().enumerate() {
            let open_time_ns = (i as i64 + 1) * HOUR_NS - 60_000_000_000;
            let bar = BarInput {
                instrument_id: BTCUSDT,
                flags: 0,
                open_time_ns,
                open: close,
                high: close,
                low: close,
                close,
                volume: 1.0,
                funding_rate: 0.0,
                position_weight: 0.0,
                action_ns: 0,
                action_ratio: 0.0,
            };
            let bytes = encode_input(open_time_ns + 60_000_000_000, 0, &[bar]);
            host.input_buffer(bytes.len())[..bytes.len()].copy_from_slice(&bytes);
            last = decode_output(host.on_bar(bytes.len())).first().map(|t| t.1);
        }
        last
    }

    /// 每小时涨跌 `step`，方向交替，整体带一个向上或向下的漂移。
    fn zigzag(n: usize, step: f64, drift: f64) -> Vec<f64> {
        let mut price = 100.0;
        (0..n)
            .map(|i| {
                price *= 1.0 + drift + if i % 2 == 0 { step } else { -step };
                price
            })
            .collect()
    }

    #[test]
    fn no_target_before_a_full_week_of_bars() {
        assert_eq!(run(&zigzag(LOOKBACK - 1, 0.01, 0.001)), None);
        assert!(run(&zigzag(LOOKBACK, 0.01, 0.001)).is_some());
    }

    #[test]
    fn long_after_a_rise_short_after_a_fall() {
        assert!(run(&zigzag(200, 0.01, 0.001)).unwrap() > 0.0);
        assert!(run(&zigzag(200, 0.01, -0.001)).unwrap() < 0.0);
    }

    #[test]
    fn position_shrinks_as_volatility_grows() {
        let calm = run(&zigzag(200, 0.002, 0.0005)).unwrap();
        let wild = run(&zigzag(200, 0.02, 0.0005)).unwrap();
        assert!(calm > wild && wild > 0.0, "calm {calm} wild {wild}");
        // 每小时 ±2%，日波动约 2% × √24 ≈ 9.8%，仓位应该在 0.02 / 0.098 ≈ 0.2 附近
        assert!((wild - 0.2).abs() < 0.02, "wild {wild}");
        assert!(calm <= 1.0);
        // 同样的输入在 wasm 里（wasmtime 加载）算出来也是这个数，一位不差。
        assert_eq!(wild, 0.2035903592612257);
    }

    /// 量本机直接跑的速度，和沙箱里的对比（docs/perf）。平时不跑：
    /// cargo test --release -p strategy -- --ignored --nocapture bench
    #[test]
    #[ignore]
    fn bench_native_calls_per_second() {
        const MINUTES: usize = 1_533_600; // 和三年回测一样多
        let mut host = Host::<Momentum>::new();
        let mut price = 50_000.0;
        let mut inputs = Vec::with_capacity(MINUTES);
        for i in 0..MINUTES {
            price *= 1.0 + if i % 2 == 0 { 0.0003 } else { -0.00029 };
            let open_time_ns = i as i64 * 60_000_000_000;
            let bar = BarInput {
                instrument_id: BTCUSDT,
                flags: 0,
                open_time_ns,
                open: price,
                high: price,
                low: price,
                close: price,
                volume: 1.0,
                funding_rate: 0.0,
                position_weight: 0.0,
                action_ns: 0,
                action_ratio: 0.0,
            };
            inputs.push(encode_input(open_time_ns + 60_000_000_000, 0, &[bar]));
        }
        let start = std::time::Instant::now();
        let mut targets = 0usize;
        for bytes in &inputs {
            host.input_buffer(bytes.len())[..bytes.len()].copy_from_slice(bytes);
            targets += decode_output(host.on_bar(bytes.len())).len();
        }
        let elapsed = start.elapsed();
        println!(
            "本机：{MINUTES} 次调用 {:.3} 秒，每次 {:.0} 纳秒，给出目标 {targets} 次",
            elapsed.as_secs_f64(),
            elapsed.as_nanos() as f64 / MINUTES as f64
        );
    }

    #[test]
    fn flat_prices_mean_no_position() {
        assert_eq!(run(&vec![100.0; 200]), Some(0.0));
    }
}
