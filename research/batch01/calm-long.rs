//! 只在波动低于平常时拿多头。 规则见 docs/research/batch-01.md。
use quant_sdk::{math, Context, InstrumentId, Spec, Strategy, Targets};

pub type Entry = CalmLong;

const BTC: InstrumentId = 1;
const ETH: InstrumentId = 2;
const FAST: usize = 10;
const SLOW: usize = 60;

/// 从第 skip 根开始往前数 n 根的对数收益率标准差。
fn vol(c: &[f64], skip: usize, n: usize) -> f64 {
    let r: Vec<f64> = (skip..skip + n)
        .map(|i| math::ln(c[i] / c[i + 1]))
        .collect();
    math::stddev(&r)
}

#[derive(Default)]
pub struct CalmLong;

impl Strategy for CalmLong {
    fn spec(&self) -> Spec {
        Spec {
            instruments: vec![BTC, ETH],
            bar_minutes: 1440,
            warmup_bars: SLOW as u32 + 1,
        }
    }

    fn on_bar(&mut self, ctx: &Context, out: &mut Targets) {
        for id in [BTC, ETH] {
            let c: Vec<f64> = ctx.bars(id).closes().collect();
            out.set(
                id,
                if vol(&c, 0, FAST) < vol(&c, 0, SLOW) {
                    0.5
                } else {
                    0.0
                },
            );
        }
    }
}
