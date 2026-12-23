//! 趋势还在，但多头太拥挤时不追。 规则见 docs/research/batch-01.md。
use quant_sdk::{math, Context, InstrumentId, Spec, Strategy, Targets};

pub type Entry = TrendCool;

const BTC: InstrumentId = 1;
const ETH: InstrumentId = 2;
const LOOK_1: usize = 10;
const LOOK_2: usize = 20;
const LOOK_3: usize = 40;
const LOOK_4: usize = 80;
const VOL_DAYS: usize = 30;
const TARGET_VOL: f64 = 0.02;
const GRID: f64 = 0.05; // 固定：仓位取整的格子，免得每天为一点点变化下单
const FUNDING_DAYS: usize = 7;
const RANK_DAYS: usize = 90;
const CROWDED: f64 = 0.8;

/// 从第 skip 根开始往前数 n 根的对数收益率标准差。
fn vol(c: &[f64], skip: usize, n: usize) -> f64 {
    let r: Vec<f64> = (skip..skip + n)
        .map(|i| math::ln(c[i] / c[i + 1]))
        .collect();
    math::stddev(&r)
}

/// 四个回看期里上涨的比例，再按波动缩小仓位。
fn trend(c: &[f64]) -> f64 {
    let looks = [LOOK_1, LOOK_2, LOOK_3, LOOK_4];
    let up = looks.iter().filter(|&&n| c[0] > c[n]).count() as f64 / looks.len() as f64;
    let w = 0.5 * up * (TARGET_VOL / vol(c, 0, VOL_DAYS)).min(1.0);
    ((w / GRID + 0.5) as i64) as f64 * GRID
}

#[derive(Default)]
pub struct TrendCool {
    rates: [Vec<f64>; 2], // 每天零点的资金费，旧的在前
    means: [Vec<f64>; 2],
}

impl Strategy for TrendCool {
    fn spec(&self) -> Spec {
        Spec {
            instruments: vec![BTC, ETH],
            bar_minutes: 1440,
            warmup_bars: LOOK_4 as u32 + 1,
        }
    }

    fn on_bar(&mut self, ctx: &Context, out: &mut Targets) {
        for (k, id) in [BTC, ETH].into_iter().enumerate() {
            let c: Vec<f64> = ctx.bars(id).closes().collect();
            self.rates[k].push(ctx.funding_rate(id));
            let n = self.rates[k].len();
            if n >= FUNDING_DAYS {
                self.means[k].push(math::mean(&self.rates[k][n - FUNDING_DAYS..]));
            }
            let m = &self.means[k];
            let mut w = 0.0;
            if m.len() >= RANK_DAYS {
                let now = m[m.len() - 1];
                let below = m[m.len() - RANK_DAYS..]
                    .iter()
                    .filter(|&&x| x < now)
                    .count();
                if below as f64 / RANK_DAYS as f64 <= CROWDED {
                    w = trend(&c);
                }
            }
            out.set(id, w);
        }
    }
}
