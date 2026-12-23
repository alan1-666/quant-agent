//! BTC 大动而 ETH 没跟上，押 ETH 补上。 规则见 docs/research/batch-01.md。
use quant_sdk::{math, Context, InstrumentId, Spec, Strategy, Targets};

pub type Entry = EthCatchup;

const BTC: InstrumentId = 1;
const ETH: InstrumentId = 2;
const VOL_DAYS: usize = 30;
const BIG_MOVE: f64 = 1.5;
const LAG: f64 = 0.5;
const HOLD: usize = 3;

/// 从第 skip 根开始往前数 n 根的对数收益率标准差。
fn vol(c: &[f64], skip: usize, n: usize) -> f64 {
    let r: Vec<f64> = (skip..skip + n)
        .map(|i| math::ln(c[i] / c[i + 1]))
        .collect();
    math::stddev(&r)
}

#[derive(Default)]
pub struct EthCatchup {
    side: f64,
    left: usize,
}

impl Strategy for EthCatchup {
    fn spec(&self) -> Spec {
        Spec {
            instruments: vec![BTC, ETH],
            bar_minutes: 1440,
            warmup_bars: VOL_DAYS as u32 + 2,
        }
    }

    fn on_bar(&mut self, ctx: &Context, out: &mut Targets) {
        let [b, e] = [BTC, ETH].map(|id| {
            let c: Vec<f64> = ctx.bars(id).closes().collect();
            math::ln(c[0] / c[1]) / vol(&c, 1, VOL_DAYS)
        });
        self.left = self.left.saturating_sub(1);
        if b.abs() > BIG_MOVE && e * b.signum() < LAG * b.abs() {
            self.side = 0.5 * b.signum();
            self.left = HOLD;
        }
        let w = if self.left > 0 { self.side } else { 0.0 };
        out.set(ETH, w);
        out.set(BTC, -w);
    }
}
