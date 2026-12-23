//! 长期向上时买短期急跌。 规则见 docs/research/batch-01.md。
use quant_sdk::{math, Context, InstrumentId, Spec, Strategy, Targets};

pub type Entry = Pullback;

const BTC: InstrumentId = 1;
const ETH: InstrumentId = 2;
const VOL_DAYS: usize = 30;
const PULL_TREND: usize = 100;
const PULL_DAYS: usize = 3;
const PULL_DEPTH: f64 = 1.0;
const PULL_HOLD: usize = 5;

/// 从第 skip 根开始往前数 n 根的对数收益率标准差。
fn vol(c: &[f64], skip: usize, n: usize) -> f64 {
    let r: Vec<f64> = (skip..skip + n)
        .map(|i| math::ln(c[i] / c[i + 1]))
        .collect();
    math::stddev(&r)
}

/// 长期向上，短期急跌。
fn pulled_back(c: &[f64]) -> bool {
    let sigma = vol(c, 0, VOL_DAYS) * math::sqrt(PULL_DAYS as f64);
    c[0] > math::mean(&c[..PULL_TREND]) && math::ln(c[0] / c[PULL_DAYS]) < -PULL_DEPTH * sigma
}

#[derive(Default)]
pub struct Pullback {
    left: [usize; 2],
}

impl Strategy for Pullback {
    fn spec(&self) -> Spec {
        Spec {
            instruments: vec![BTC, ETH],
            bar_minutes: 1440,
            warmup_bars: PULL_TREND as u32,
        }
    }

    fn on_bar(&mut self, ctx: &Context, out: &mut Targets) {
        for (k, id) in [BTC, ETH].into_iter().enumerate() {
            let c: Vec<f64> = ctx.bars(id).closes().collect();
            self.left[k] = self.left[k].saturating_sub(1);
            if pulled_back(&c) {
                self.left[k] = PULL_HOLD;
            }
            out.set(id, if self.left[k] > 0 { 0.5 } else { 0.0 });
        }
    }
}
