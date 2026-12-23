//! 四个来源不同的弱信号取平均。 规则见 docs/research/batch-01.md。
use quant_sdk::{math, BarSeries, Context, InstrumentId, Spec, Strategy, Targets};

pub type Entry = Combo;

const BTC: InstrumentId = 1;
const ETH: InstrumentId = 2;
const LOOK_1: usize = 10;
const LOOK_2: usize = 20;
const LOOK_3: usize = 40;
const LOOK_4: usize = 80;
const VOL_DAYS: usize = 30;
const TARGET_VOL: f64 = 0.02;
const GRID: f64 = 0.05; // 固定：仓位取整的格子，免得每天为一点点变化下单
const FAST: usize = 10;
const SLOW: usize = 60;
const PANIC_VOL_DAYS: usize = 30;
const PANIC_DROP: f64 = 2.0;
const PANIC_VOLUME: f64 = 1.5;
const PANIC_HOLD: usize = 3;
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

/// 四个回看期里上涨的比例，再按波动缩小仓位。
fn trend(c: &[f64]) -> f64 {
    let looks = [LOOK_1, LOOK_2, LOOK_3, LOOK_4];
    let up = looks.iter().filter(|&&n| c[0] > c[n]).count() as f64 / looks.len() as f64;
    let w = 0.5 * up * (TARGET_VOL / vol(c, 0, VOL_DAYS)).min(1.0);
    ((w / GRID + 0.5) as i64) as f64 * GRID
}

/// 放量暴跌。
fn panic_drop(bars: &BarSeries, c: &[f64]) -> bool {
    let before: Vec<f64> = (1..=PANIC_VOL_DAYS).map(|i| bars.get(i).volume).collect();
    math::ln(c[0] / c[1]) < -PANIC_DROP * vol(c, 1, PANIC_VOL_DAYS)
        && bars.get(0).volume > PANIC_VOLUME * math::mean(&before)
}

/// 长期向上，短期急跌。
fn pulled_back(c: &[f64]) -> bool {
    let sigma = vol(c, 0, VOL_DAYS) * math::sqrt(PULL_DAYS as f64);
    c[0] > math::mean(&c[..PULL_TREND]) && math::ln(c[0] / c[PULL_DAYS]) < -PULL_DEPTH * sigma
}

#[derive(Default)]
pub struct Combo {
    panic_left: [usize; 2],
    pull_left: [usize; 2],
}

impl Strategy for Combo {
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
            self.panic_left[k] = self.panic_left[k].saturating_sub(1);
            if panic_drop(ctx.bars(id), &c) {
                self.panic_left[k] = PANIC_HOLD;
            }
            self.pull_left[k] = self.pull_left[k].saturating_sub(1);
            if pulled_back(&c) {
                self.pull_left[k] = PULL_HOLD;
            }
            let on = |yes: bool| if yes { 0.5 } else { 0.0 };
            out.set(
                id,
                math::mean(&[
                    trend(&c),
                    on(vol(&c, 0, FAST) < vol(&c, 0, SLOW)),
                    on(self.panic_left[k] > 0),
                    on(self.pull_left[k] > 0),
                ]),
            );
        }
    }
}
