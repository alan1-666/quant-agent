//! 资金费低的做多，高的做空，仓位按名次分。 规则见 docs/research/batch-02.md。
use std::collections::BTreeMap;

use quant_sdk::{Context, InstrumentId, Spec, Strategy, Targets};

pub type Entry = FundingCarry;

// 锁箱之前入选过名单的全部币，含已下架的。某一刻能交易哪些看 ctx.active_ids()
const POOL: [InstrumentId; 61] = [
    1, 2, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28,
    29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52,
    53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63, 64,
];
const DAY_NS: i64 = 86_400_000_000_000; // 固定：一天的纳秒数
const RATE_SCALE: f64 = 100_000_000.0; // 固定：费率换成 10^-8 的整数，相等就是真的相等
const FUNDING_DAYS: usize = 7;
const REBALANCE_DAYS: i64 = 7;
const MIN_COINS: usize = 10;

#[derive(Default)]
pub struct FundingCarry {
    rates: BTreeMap<InstrumentId, (i64, Vec<i64>)>, // 每个币：最近一次记的时刻，最近几天零点的费率
}

impl Strategy for FundingCarry {
    fn spec(&self) -> Spec {
        Spec {
            instruments: POOL.to_vec(),
            bar_minutes: 1440,
            warmup_bars: 1, // 不看 K 线，资金费自己记
        }
    }

    fn rolling_members(&self) -> bool {
        true
    }

    fn on_bar(&mut self, ctx: &Context, out: &mut Targets) {
        let now = ctx.now_ns();
        for id in ctx.active_ids() {
            let (last, rates) = self.rates.entry(id).or_default();
            if *last + DAY_NS != now {
                rates.clear(); // 中间断过，重新攒
            }
            *last = now;
            rates.push((ctx.funding_rate(id) * RATE_SCALE).round() as i64);
            if rates.len() > FUNDING_DAYS {
                rates.remove(0);
            }
        }
        if now / DAY_NS % REBALANCE_DAYS != 0 {
            return;
        }
        let mut ready: Vec<(InstrumentId, i64)> = Vec::new();
        for id in ctx.active_ids() {
            out.set(id, 0.0);
            let rates = &self.rates[&id].1;
            if rates.len() == FUNDING_DAYS {
                ready.push((id, rates.iter().sum()));
            }
        }
        if ready.len() < MIN_COINS {
            return;
        }
        // 费率比它高的个数减去比它低的个数。加起来正好是 0，所以多空各一半
        let rank = |rate: i64| ready.iter().map(|&(_, r)| (r - rate).signum()).sum::<i64>();
        let total: i64 = ready.iter().map(|&(_, r)| rank(r).abs()).sum();
        if total > 0 {
            for &(id, rate) in &ready {
                out.set(id, rank(rate) as f64 / total as f64);
            }
        }
    }
}
