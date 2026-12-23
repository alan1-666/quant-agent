//! 多资金费低的，空资金费高的，对冲掉大盘。 规则见 docs/research/batch-01.md。
use quant_sdk::{math, Context, InstrumentId, Spec, Strategy, Targets};

pub type Entry = FundingSpread;

const BTC: InstrumentId = 1;
const ETH: InstrumentId = 2;
const FUNDING_DAYS: usize = 7;
const MIN_GAP: f64 = 0.00003;

#[derive(Default)]
pub struct FundingSpread {
    rates: [Vec<f64>; 2],
}

impl Strategy for FundingSpread {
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
        }
        let n = self.rates[0].len();
        if n < FUNDING_DAYS {
            return;
        }
        let gap = math::mean(&self.rates[0][n - FUNDING_DAYS..])
            - math::mean(&self.rates[1][n - FUNDING_DAYS..]);
        let w = if gap.abs() > MIN_GAP {
            0.5 * gap.signum()
        } else {
            0.0
        };
        out.set(BTC, -w);
        out.set(ETH, w);
    }
}
