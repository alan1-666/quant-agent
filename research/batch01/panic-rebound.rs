//! 强平会让价格跌过头，跌完做多几天。 规则见 docs/research/batch-01.md。
use quant_sdk::{math, BarSeries, Context, InstrumentId, Spec, Strategy, Targets};

pub type Entry = PanicRebound;

const BTC: InstrumentId = 1;
const ETH: InstrumentId = 2;
const PANIC_VOL_DAYS: usize = 30;
const PANIC_DROP: f64 = 2.0;
const PANIC_VOLUME: f64 = 1.5;
const PANIC_HOLD: usize = 3;

/// 从第 skip 根开始往前数 n 根的对数收益率标准差。
fn vol(c: &[f64], skip: usize, n: usize) -> f64 {
    let r: Vec<f64> = (skip..skip + n)
        .map(|i| math::ln(c[i] / c[i + 1]))
        .collect();
    math::stddev(&r)
}

/// 放量暴跌。
fn panic_drop(bars: &BarSeries, c: &[f64]) -> bool {
    let before: Vec<f64> = (1..=PANIC_VOL_DAYS).map(|i| bars.get(i).volume).collect();
    math::ln(c[0] / c[1]) < -PANIC_DROP * vol(c, 1, PANIC_VOL_DAYS)
        && bars.get(0).volume > PANIC_VOLUME * math::mean(&before)
}

#[derive(Default)]
pub struct PanicRebound {
    left: [usize; 2],
}

impl Strategy for PanicRebound {
    fn spec(&self) -> Spec {
        Spec {
            instruments: vec![BTC, ETH],
            bar_minutes: 1440,
            warmup_bars: PANIC_VOL_DAYS as u32 + 2,
        }
    }

    fn on_bar(&mut self, ctx: &Context, out: &mut Targets) {
        for (k, id) in [BTC, ETH].into_iter().enumerate() {
            let c: Vec<f64> = ctx.bars(id).closes().collect();
            self.left[k] = self.left[k].saturating_sub(1);
            if panic_drop(ctx.bars(id), &c) {
                self.left[k] = PANIC_HOLD;
            }
            out.set(id, if self.left[k] > 0 { 0.5 } else { 0.0 });
        }
    }
}
