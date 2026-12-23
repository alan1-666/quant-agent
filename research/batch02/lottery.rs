//! 单日暴涨过的做空，没有的做多。 规则见 docs/research/batch-02.md。
use quant_sdk::{math, Context, InstrumentId, Spec, Strategy, Targets};

pub type Entry = Lottery;

// 锁箱之前入选过名单的全部币，含已下架的。某一刻能交易哪些看 ctx.active_ids()
const POOL: [InstrumentId; 61] = [
    1, 2, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28,
    29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52,
    53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63, 64,
];
const DAY_NS: i64 = 86_400_000_000_000; // 固定：一天的纳秒数
const LOOK: usize = 28;
const REBALANCE_DAYS: i64 = 7;
const SIDE: f64 = 0.3; // 每边占能交易的几成
const MIN_COINS: usize = 10;

/// 分数最高的 k 个平分 +0.5，最低的 k 个平分 −0.5，其余归零。币太少就全部空仓。
fn long_short(mut scores: Vec<(InstrumentId, f64)>, out: &mut Targets) {
    scores.sort_by(|a, b| b.1.total_cmp(&a.1)); // 稳定排序，同分的保持名单里的先后
    let n = scores.len();
    let k = if n < MIN_COINS {
        0
    } else {
        (n as f64 * SIDE) as usize
    };
    for (i, (id, _)) in scores.into_iter().enumerate() {
        let w = if i < k {
            0.5 / k as f64
        } else if i >= n - k {
            -0.5 / k as f64
        } else {
            0.0
        };
        out.set(id, w);
    }
}

/// 最近 LOOK 天的对数收益率，新的在前。
fn returns(ctx: &Context, id: InstrumentId) -> Vec<f64> {
    let c: Vec<f64> = ctx.bars(id).closes().collect();
    (0..LOOK).map(|i| math::ln(c[i] / c[i + 1])).collect()
}

fn score(ctx: &Context, id: InstrumentId) -> f64 {
    -returns(ctx, id)
        .into_iter()
        .fold(f64::NEG_INFINITY, f64::max)
}

#[derive(Default)]
pub struct Lottery;

impl Strategy for Lottery {
    fn spec(&self) -> Spec {
        Spec {
            instruments: POOL.to_vec(),
            bar_minutes: 1440,
            warmup_bars: LOOK as u32 + 1,
        }
    }

    fn rolling_members(&self) -> bool {
        true
    }

    fn on_bar(&mut self, ctx: &Context, out: &mut Targets) {
        if ctx.now_ns() / DAY_NS % REBALANCE_DAYS != 0 {
            return;
        }
        let scores = ctx.active_ids().map(|id| (id, score(ctx, id))).collect();
        long_short(scores, out);
    }
}
