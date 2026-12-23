//! 资金费转负，空头拥挤，容易被逼平仓。 规则见 docs/research/batch-01.md。
use quant_sdk::{math, Context, InstrumentId, Spec, Strategy, Targets};

pub type Entry = FundingWashout;

const BTC: InstrumentId = 1;
const ETH: InstrumentId = 2;
const FUNDING_DAYS: usize = 3;
const HOLD: usize = 7;

#[derive(Default)]
pub struct FundingWashout {
    rates: [Vec<f64>; 2],
    left: [usize; 2],
}

impl Strategy for FundingWashout {
    fn spec(&self) -> Spec {
        Spec {
            instruments: vec![BTC, ETH],
            bar_minutes: 1440,
            warmup_bars: 1,
        }
    }

    fn on_bar(&mut self, ctx: &Context, out: &mut Targets) {
        for (k, id) in [BTC, ETH].into_iter().enumerate() {
            self.rates[k].push(ctx.funding_rate(id));
            let n = self.rates[k].len();
            if n >= FUNDING_DAYS && math::mean(&self.rates[k][n - FUNDING_DAYS..]) < 0.0 {
                self.left[k] = HOLD;
            } else {
                self.left[k] = self.left[k].saturating_sub(1);
            }
            out.set(id, if self.left[k] > 0 { 0.5 } else { 0.0 });
        }
    }
}
