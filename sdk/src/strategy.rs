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

/// 正股的一次分红或拆股，已经公布、还没生效。只有股票合约有。
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct CorpAction {
    pub kind: CorpActionKind,
    /// 什么时候生效，纳秒：分红在这一刻结算，拆股在这一刻停盘。
    pub at_ns: i64,
    /// 分红：每份分多少 ÷ 现在的价格，0.02 就是 2%。金额可能是预估的，后面会变。
    /// 拆股：一股变几股，一拆八是 8，八合一是 0.125。
    pub ratio: f64,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum CorpActionKind {
    Dividend,
    Split,
}

pub(crate) struct Slot {
    pub id: InstrumentId,
    pub series: BarSeries,
    pub funding_rate: f64,
    pub position_weight: f64,
    pub next_action: Option<CorpAction>,
    pub active: bool,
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

    /// 这个品种现在能不能交易：在线，而且攒够了 `warmup_bars` 根。
    /// 只有声明了 [`Strategy::rolling_members`] 的策略才需要看；其他策略里永远是 true。
    pub fn active(&self, id: InstrumentId) -> bool {
        self.slot(id).active
    }

    /// 现在能交易的品种，按声明的顺序。
    pub fn active_ids(&self) -> impl Iterator<Item = InstrumentId> + '_ {
        self.slots.iter().filter(|s| s.active).map(|s| s.id)
    }

    /// 已收盘的 K 线，`get(0)` 是最新的。`active` 的品种保证至少有 `warmup_bars` 根。
    /// 不同品种的 `get(i)` 是同一个窗口；某个品种缺了一个窗口，其他品种的那一根也不会出现
    /// （成员会变的策略：缺的那个品种从头攒，其他品种不受影响）。
    ///
    /// 股票合约的价格按分红和拆股换算过，不会有假的跳空，但绝对的高低和成交价不一样，
    /// 策略重新加载以后也会变：只看比例，不要看某个价位。
    pub fn bars(&self, id: InstrumentId) -> &BarSeries {
        &self.slot(id).series
    }

    /// 最近一次结算的资金费率。分红的结算不算在里面。
    pub fn funding_rate(&self, id: InstrumentId) -> f64 {
        self.slot(id).funding_rate
    }

    /// 当前实际持仓占本策略资金的比例。
    pub fn position_weight(&self, id: InstrumentId) -> f64 {
        self.slot(id).position_weight
    }

    /// 下一件已经公布、还没生效的分红或拆股。还没公布的看不到。
    /// 拆股前后（停盘前 2 小时到恢复后 1 小时）宿主会让这个品种空仓，策略不用自己躲。
    pub fn next_action(&self, id: InstrumentId) -> Option<CorpAction> {
        self.slot(id).next_action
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

    /// 成员会不会变。默认 false：要等所有品种都有数据才开始，一个缺数据，整个策略都等着。
    ///
    /// true 用在几十个币之间比强弱：币可以中途上线、下线。每个品种各自攒 `warmup_bars` 根；
    /// 只要有一个能交易就会调用 `on_bar`。策略只能给 `ctx.active(id)` 的品种设非零目标；
    /// 掉出去的品种，目标自动归零。
    fn rolling_members(&self) -> bool {
        false
    }

    /// 每当一根 `bar_minutes` 分钟的 K 线收盘时调用一次。
    fn on_bar(&mut self, ctx: &Context, out: &mut Targets);
}
