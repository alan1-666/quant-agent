//! K 线和按周期合成。

pub const MINUTE_NS: i64 = 60_000_000_000;

#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Bar {
    /// 开始时刻，纳秒。
    pub open_time_ns: i64,
    pub open: f64,
    pub high: f64,
    pub low: f64,
    pub close: f64,
    pub volume: f64,
}

/// 最近若干根已收盘的 K 线。下标 0 是最新的一根，1 是上一根，以此类推。
#[derive(Debug)]
pub struct BarSeries {
    bars: Vec<Bar>, // 环形缓冲，head 指向下一个要写的位置
    head: usize,
    len: usize,
}

impl BarSeries {
    pub(crate) fn new(capacity: usize) -> Self {
        Self {
            bars: Vec::with_capacity(capacity.max(1)),
            head: 0,
            len: 0,
        }
    }

    pub(crate) fn push(&mut self, bar: Bar) {
        let capacity = self.bars.capacity();
        if self.bars.len() < capacity {
            self.bars.push(bar);
        } else {
            self.bars[self.head] = bar;
        }
        self.head = (self.head + 1) % capacity;
        self.len = (self.len + 1).min(capacity);
    }

    pub(crate) fn clear(&mut self) {
        self.bars.clear(); // 容量不变
        self.head = 0;
        self.len = 0;
    }

    pub fn len(&self) -> usize {
        self.len
    }

    pub fn is_empty(&self) -> bool {
        self.len == 0
    }

    /// 第 `ago` 根之前的 K 线，0 是最新的。超出已有的数量会 panic，信息里说明有几根。
    pub fn get(&self, ago: usize) -> &Bar {
        assert!(
            ago < self.len,
            "要看 {ago} 根之前的 K 线，但只有 {} 根",
            self.len
        );
        let capacity = self.bars.capacity();
        &self.bars[(self.head + capacity - 1 - ago) % capacity]
    }

    /// 收盘价，从最新的往前。
    pub fn closes(&self) -> impl Iterator<Item = f64> + '_ {
        (0..self.len).map(|i| self.get(i).close)
    }
}

/// 把 1 分钟线合成 N 分钟线。窗口按整点对齐：60 分钟线就是每小时 00 分到 59 分。
///
/// 只有收到窗口的最后一分钟才出一根 K 线。中途缺了几分钟照样出；
/// 缺的恰好是最后一分钟，这个窗口就没有 K 线。上游保证正常情况下不缺（架构文档 §3）。
#[derive(Debug)]
pub(crate) struct Aggregator {
    period_ns: i64,
    partial: Option<Bar>,
}

impl Aggregator {
    pub(crate) fn new(bar_minutes: u32) -> Self {
        assert!(bar_minutes >= 1, "bar_minutes 至少是 1");
        Self {
            period_ns: bar_minutes as i64 * MINUTE_NS,
            partial: None,
        }
    }

    /// 这根 1 分钟线是不是某个窗口的最后一分钟。
    pub(crate) fn closes_window(&self, open_time_ns: i64) -> bool {
        (open_time_ns + MINUTE_NS).rem_euclid(self.period_ns) == 0
    }

    pub(crate) fn push(&mut self, minute: Bar) -> Option<Bar> {
        assert!(
            minute.open_time_ns.rem_euclid(MINUTE_NS) == 0,
            "1 分钟线的开始时刻不是整分钟：{}",
            minute.open_time_ns
        );
        let window = minute.open_time_ns - minute.open_time_ns.rem_euclid(self.period_ns);
        let merged = match self.partial {
            Some(p) if p.open_time_ns == window => Bar {
                open_time_ns: window,
                open: p.open,
                high: p.high.max(minute.high),
                low: p.low.min(minute.low),
                close: minute.close,
                volume: p.volume + minute.volume,
            },
            _ => Bar {
                open_time_ns: window,
                ..minute
            }, // 新窗口；上一个没收完的丢掉
        };
        if self.closes_window(minute.open_time_ns) {
            self.partial = None;
            Some(merged)
        } else {
            self.partial = Some(merged);
            None
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn minute(i: i64, open: f64, high: f64, low: f64, close: f64, volume: f64) -> Bar {
        Bar {
            open_time_ns: i * MINUTE_NS,
            open,
            high,
            low,
            close,
            volume,
        }
    }

    #[test]
    fn series_keeps_the_latest_bars_newest_first() {
        let mut s = BarSeries::new(3);
        assert!(s.is_empty());
        for i in 0..5 {
            s.push(minute(i, 0.0, 0.0, 0.0, i as f64, 0.0));
        }
        assert_eq!(s.len(), 3);
        assert_eq!(s.closes().collect::<Vec<_>>(), vec![4.0, 3.0, 2.0]);
        assert_eq!(s.get(2).open_time_ns, 2 * MINUTE_NS);
    }

    #[test]
    #[should_panic(expected = "只有 1 根")]
    fn series_panics_with_a_clear_message_when_looking_too_far_back() {
        let mut s = BarSeries::new(3);
        s.push(minute(0, 0.0, 0.0, 0.0, 0.0, 0.0));
        s.get(1);
    }

    #[test]
    fn aggregates_three_minutes_into_one_bar() {
        let mut a = Aggregator::new(3);
        assert_eq!(a.push(minute(3, 10.0, 12.0, 9.0, 11.0, 1.0)), None);
        assert_eq!(a.push(minute(4, 11.0, 15.0, 10.0, 14.0, 2.0)), None);
        assert_eq!(
            a.push(minute(5, 14.0, 14.5, 8.0, 9.0, 4.0)),
            Some(Bar {
                open_time_ns: 3 * MINUTE_NS,
                open: 10.0,
                high: 15.0,
                low: 8.0,
                close: 9.0,
                volume: 7.0
            })
        );
        // 下一个窗口从头开始，不带上一个窗口的数据
        assert_eq!(a.push(minute(6, 1.0, 1.0, 1.0, 1.0, 1.0)), None);
    }

    #[test]
    fn one_minute_period_passes_bars_through() {
        let mut a = Aggregator::new(1);
        let bar = minute(7, 1.0, 2.0, 0.5, 1.5, 3.0);
        assert_eq!(a.push(bar), Some(bar));
    }

    #[test]
    fn a_gap_in_the_middle_still_closes_but_a_missing_last_minute_drops_the_window() {
        let mut a = Aggregator::new(3);
        a.push(minute(0, 1.0, 1.0, 1.0, 1.0, 1.0));
        // 缺第 1 分钟，第 2 分钟到了：照样出，只是少了一分钟的量
        let bar = a.push(minute(2, 2.0, 3.0, 2.0, 3.0, 1.0)).unwrap();
        assert_eq!((bar.open, bar.close, bar.volume), (1.0, 3.0, 2.0));
        // 第二个窗口缺最后一分钟：没有 K 线，残留的部分也不会混进下一个窗口
        a.push(minute(3, 9.0, 9.0, 9.0, 9.0, 9.0));
        a.push(minute(4, 9.0, 9.0, 9.0, 9.0, 9.0));
        assert_eq!(a.push(minute(6, 5.0, 5.0, 5.0, 5.0, 1.0)), None);
        let next = a.push(minute(8, 6.0, 6.0, 6.0, 6.0, 1.0)).unwrap();
        assert_eq!(
            (next.open_time_ns, next.open, next.volume),
            (6 * MINUTE_NS, 5.0, 2.0)
        );
    }

    #[test]
    fn windows_align_to_the_epoch_for_negative_times_too() {
        let a = Aggregator::new(60);
        assert!(a.closes_window(59 * MINUTE_NS));
        assert!(!a.closes_window(58 * MINUTE_NS));
        assert!(a.closes_window(-MINUTE_NS));
    }
}
