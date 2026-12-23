//! 波动压缩以后，跟着突破的方向走。 规则见 docs/research/batch-01.md。
use quant_sdk::{math, Context, InstrumentId, Spec, Strategy, Targets};

pub type Entry = SqueezeBreakout;

const BTC: InstrumentId = 1;
const ETH: InstrumentId = 2;
const FAST: usize = 10;
const SLOW: usize = 60;
const SQUEEZE: f64 = 0.7;
const RANGE: usize = 10;
const HOLD: usize = 10;

/// 从第 skip 根开始往前数 n 根的对数收益率标准差。
fn vol(c: &[f64], skip: usize, n: usize) -> f64 {
    let r: Vec<f64> = (skip..skip + n)
        .map(|i| math::ln(c[i] / c[i + 1]))
        .collect();
    math::stddev(&r)
}

#[derive(Default)]
pub struct SqueezeBreakout {
    side: [f64; 2],
    left: [usize; 2],
}

impl Strategy for SqueezeBreakout {
    fn spec(&self) -> Spec {
        Spec {
            instruments: vec![BTC, ETH],
            bar_minutes: 1440,
            warmup_bars: SLOW as u32 + 2,
        }
    }

    fn on_bar(&mut self, ctx: &Context, out: &mut Targets) {
        for (k, id) in [BTC, ETH].into_iter().enumerate() {
            let bars = ctx.bars(id);
            let c: Vec<f64> = bars.closes().collect();
            let high = (1..=RANGE)
                .map(|i| bars.get(i).high)
                .fold(f64::MIN, f64::max);
            let low = (1..=RANGE)
                .map(|i| bars.get(i).low)
                .fold(f64::MAX, f64::min);
            self.left[k] = self.left[k].saturating_sub(1);
            if vol(&c, 1, FAST) < SQUEEZE * vol(&c, 1, SLOW) && (c[0] > high || c[0] < low) {
                self.side[k] = if c[0] > high { 0.5 } else { -0.5 };
                self.left[k] = HOLD;
            }
            out.set(id, if self.left[k] > 0 { self.side[k] } else { 0.0 });
        }
    }
}
