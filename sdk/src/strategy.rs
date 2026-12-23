//! 策略要实现的接口。策略只看已收盘的 K 线，只输出目标仓位比例，碰不到时间、文件、网络和资金规模。

use crate::bars::BarSeries;

pub type InstrumentId = u32;

/// 策略的静态声明。
pub struct Spec {
    /// 用到的品种，不能为空、不能重复。
    pub instruments: Vec<InstrumentId>,
    /// 用几分钟的 K 线：1、5、15、60……由 1 分钟线合成。
    pub bar_minutes: u32,
    /// 需要回看多少根 K 线。每个品种攒够这么多根才开始调用 `on_bar`，
    /// 之后 `ctx.bars(id)` 里也只保留最近这么多根。
    pub warmup_bars: u32,
}

pub(crate) struct Slot {
    pub id: InstrumentId,
    pub series: BarSeries,
    pub funding_rate: f64,
    pub position_weight: f64,
}

/// 只读视图。
pub struct Context<'a> {
    pub(crate) slots: &'a [Slot],
    pub(crate) now_ns: i64,
}

impl Context<'_> {
    fn slot(&self, id: InstrumentId) -> &Slot {
        match self.slots.iter().find(|s| s.id == id) {
            Some(s) => s,
            None => panic!("品种 {id} 不在 spec().instruments 里"),
        }
    }

    /// 已收盘的 K 线，`get(0)` 是最新的。保证至少有 `warmup_bars` 根。
    /// 不同品种的 `get(i)` 是同一个窗口；某个品种缺了一个窗口，其他品种的那一根也不会出现。
    pub fn bars(&self, id: InstrumentId) -> &BarSeries {
        &self.slot(id).series
    }

    /// 最新的资金费率。
    pub fn funding_rate(&self, id: InstrumentId) -> f64 {
        self.slot(id).funding_rate
    }

    /// 当前实际持仓占本策略资金的比例。
    pub fn position_weight(&self, id: InstrumentId) -> f64 {
        self.slot(id).position_weight
    }

    /// 当前时刻（这根 K 线收盘的时刻），纳秒。
    pub fn now_ns(&self) -> i64 {
        self.now_ns
    }
}

/// 策略的输出：每个品种的目标仓位比例。没设的品种视为不变。
#[derive(Default)]
pub struct Targets {
    pub(crate) items: Vec<(InstrumentId, f64)>,
}

impl Targets {
    /// 目标仓位占本策略资金的比例。1 是满仓做多，−1 是满仓做空，0 是空仓。
    /// 几个品种共用同一份资金：所有品种目标的绝对值加起来不能超过 1，超过了这次运行会失败。
    /// 超出 [-1, 1] 的会被截到边界；NaN 和无穷大会 panic。同一个品种设多次，以最后一次为准。
    pub fn set(&mut self, id: InstrumentId, weight: f64) {
        assert!(
            weight.is_finite(),
            "品种 {id} 的目标仓位不是有限的数：{weight}"
        );
        let weight = weight.clamp(-1.0, 1.0);
        match self.items.iter_mut().find(|(i, _)| *i == id) {
            Some(item) => item.1 = weight,
            None => self.items.push((id, weight)),
        }
    }
}

pub trait Strategy: Default {
    fn spec(&self) -> Spec;

    /// 每当一根 `bar_minutes` 分钟的 K 线收盘时调用一次。
    fn on_bar(&mut self, ctx: &Context, out: &mut Targets);
}
