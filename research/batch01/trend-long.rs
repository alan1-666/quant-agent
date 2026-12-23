//! 趋势会延续：涨得越齐，仓位越大。 规则见 docs/research/batch-01.md。
use quant_sdk::{math, Context, InstrumentId, Spec, Strategy, Targets};

pub type Entry = TrendLong;

const BTC: InstrumentId = 1;
const ETH: InstrumentId = 2;
const LOOK_1: usize = 10;
const LOOK_2: usize = 20;
const LOOK_3: usize = 40;
const LOOK_4: usize = 80;
const VOL_DAYS: usize = 30;
const TARGET_VOL: f64 = 0.02;
const GRID: f64 = 0.05; // 固定：仓位取整的格子，免得每天为一点点变化下单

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
pub struct TrendLong;

impl Strategy for TrendLong {
    fn spec(&self) -> Spec {
        Spec {
            instruments: vec![BTC, ETH],
            bar_minutes: 1440,
            warmup_bars: LOOK_4 as u32 + 1,
        }
    }

    fn on_bar(&mut self, ctx: &Context, out: &mut Targets) {
        for id in [BTC, ETH] {
            let c: Vec<f64> = ctx.bars(id).closes().collect();
            out.set(id, trend(&c));
        }
    }
}
