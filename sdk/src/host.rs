//! 模块内部的「宿主侧胶水」：解码输入、合成 K 线、调用策略、编码输出。
//! 全是安全代码，按字节切片工作；和 wasm 线性内存打交道的那几行在 `export_strategy!` 宏里。

use std::sync::Mutex;

use crate::abi::{self, BAR_INPUT, FLAG_ROLLING, FLAG_WARMUP, INPUT_HEADER, SPEC_HEADER};
use crate::bars::{Aggregator, Bar, BarSeries, MINUTE_NS};
use crate::strategy::{Context, CorpAction, CorpActionKind, Slot, Spec, Strategy, Targets};

const PANIC_TEXT_MAX: usize = 1024;

/// panic 信息：前 4 字节是长度，后面是 UTF-8 文本。trap 之后宿主直接读这块内存。
static PANIC_BUF: Mutex<[u8; 4 + PANIC_TEXT_MAX]> = Mutex::new([0; 4 + PANIC_TEXT_MAX]);

fn record_panic(text: &str) {
    let mut buf = PANIC_BUF.lock().unwrap_or_else(|e| e.into_inner());
    let mut len = text.len().min(PANIC_TEXT_MAX);
    while !text.is_char_boundary(len) {
        len -= 1; // 不在一个字的中间截断
    }
    buf[..4].copy_from_slice(&(len as u32).to_le_bytes());
    buf[4..4 + len].copy_from_slice(&text.as_bytes()[..len]);
}

pub fn panic_buf_ptr() -> *const u8 {
    PANIC_BUF.lock().unwrap_or_else(|e| e.into_inner()).as_ptr()
}

pub struct Host<S: Strategy> {
    strategy: S,
    spec: Spec,
    rolling: bool,
    spec_bytes: Vec<u8>,
    input: Vec<u8>,
    output: Vec<u8>,
    slots: Vec<Slot>,
    aggregators: Vec<Aggregator>,
    closed: Vec<Option<Bar>>, // 这一分钟各品种收盘的 K 线，每次调用重新填
    targets: Targets,
}

impl<S: Strategy> Default for Host<S> {
    fn default() -> Self {
        Self::new()
    }
}

impl<S: Strategy> Host<S> {
    pub fn new() -> Self {
        std::panic::set_hook(Box::new(|info| record_panic(&info.to_string())));
        let strategy = S::default();
        let spec = strategy.spec();
        let rolling = strategy.rolling_members();
        assert!(!spec.instruments.is_empty(), "spec().instruments 不能为空");
        assert!(spec.bar_minutes >= 1, "spec().bar_minutes 至少是 1");
        assert!(spec.warmup_bars >= 1, "spec().warmup_bars 至少是 1");
        for (i, id) in spec.instruments.iter().enumerate() {
            assert!(
                !spec.instruments[..i].contains(id),
                "spec().instruments 里品种 {id} 重复了"
            );
        }

        let mut spec_bytes = Vec::with_capacity(SPEC_HEADER + 4 * spec.instruments.len());
        for v in [
            abi::ABI_VERSION,
            spec.bar_minutes,
            spec.warmup_bars,
            spec.instruments.len() as u32,
            if rolling { FLAG_ROLLING } else { 0 },
        ] {
            spec_bytes.extend_from_slice(&v.to_le_bytes());
        }
        for id in &spec.instruments {
            spec_bytes.extend_from_slice(&id.to_le_bytes());
        }

        let slots = spec
            .instruments
            .iter()
            .map(|&id| Slot {
                id,
                series: BarSeries::new(spec.warmup_bars as usize),
                funding_rate: 0.0,
                position_weight: 0.0,
                next_action: None,
                active: !rolling,
            })
            .collect();
        let aggregators = spec
            .instruments
            .iter()
            .map(|_| Aggregator::new(spec.bar_minutes))
            .collect();
        let closed = vec![None; spec.instruments.len()];
        Self {
            strategy,
            spec,
            rolling,
            spec_bytes,
            input: Vec::new(),
            output: Vec::new(),
            slots,
            aggregators,
            closed,
            targets: Targets::default(),
        }
    }

    pub fn spec_bytes(&self) -> &[u8] {
        &self.spec_bytes
    }

    /// 一块至少 `bytes` 字节的缓冲区，宿主把输入写进去。
    pub fn input_buffer(&mut self, bytes: usize) -> &mut [u8] {
        if self.input.len() < bytes {
            self.input.resize(bytes, 0);
        }
        &mut self.input
    }

    /// 处理输入缓冲区里的前 `len` 字节，返回编码好的输出。
    pub fn on_bar(&mut self, len: usize) -> &[u8] {
        assert!(
            len <= self.input.len(),
            "输入长度 {len} 超过了缓冲区 {}",
            self.input.len()
        );
        let input = &self.input[..len];
        let now_ns = abi::i64_at(input, 0);
        let n_bars = abi::u32_at(input, 8) as usize;
        let warmup = abi::u32_at(input, 12) & FLAG_WARMUP != 0;
        assert!(
            len == INPUT_HEADER + n_bars * BAR_INPUT,
            "输入长度 {len} 和 K 线数 {n_bars} 对不上"
        );

        self.closed.fill(None);
        let mut from = 0; // 宿主按声明的顺序给，从上一个的后面找起；找不到再从头找
        for i in 0..n_bars {
            let at = INPUT_HEADER + i * BAR_INPUT;
            let id = abi::u32_at(input, at);
            let index = (from..self.slots.len())
                .chain(0..from)
                .find(|&k| self.slots[k].id == id);
            let Some(index) = index else {
                panic!("输入里的品种 {id} 不在 spec().instruments 里")
            };
            from = index + 1;
            let minute = Bar {
                open_time_ns: abi::i64_at(input, at + 8),
                open: abi::f64_at(input, at + 16),
                high: abi::f64_at(input, at + 24),
                low: abi::f64_at(input, at + 32),
                close: abi::f64_at(input, at + 40),
                volume: abi::f64_at(input, at + 48),
            };
            self.slots[index].funding_rate = abi::f64_at(input, at + 56);
            self.slots[index].position_weight = abi::f64_at(input, at + 64);
            let kind = match abi::u32_at(input, at + 4) & abi::ACTION_MASK {
                abi::ACTION_DIVIDEND => Some(CorpActionKind::Dividend),
                abi::ACTION_SPLIT => Some(CorpActionKind::Split),
                _ => None,
            };
            self.slots[index].next_action = kind.map(|kind| CorpAction {
                kind,
                at_ns: abi::i64_at(input, at + 72),
                ratio: abi::f64_at(input, at + 80),
            });
            self.closed[index] = self.aggregators[index].push(minute);
        }

        self.targets.items.clear();
        if self.rolling {
            self.step_rolling(now_ns);
        } else {
            self.step_fixed(now_ns);
        }
        if warmup {
            self.targets.items.clear(); // 预热：状态照常更新，输出不算数
        }

        self.output.clear();
        self.output
            .extend_from_slice(&(self.targets.items.len() as u32).to_le_bytes());
        self.output.extend_from_slice(&0u32.to_le_bytes());
        for (id, weight) in &self.targets.items {
            self.output.extend_from_slice(&id.to_le_bytes());
            self.output.extend_from_slice(&0u32.to_le_bytes());
            self.output.extend_from_slice(&weight.to_le_bytes());
        }
        &self.output
    }

    /// 成员固定：每个品种都有这个窗口的 K 线才收下，缺一个就都不要。
    /// 这样 bars(a).get(i) 和 bars(b).get(i) 永远是同一个窗口，按下标比较不会错位。
    fn step_fixed(&mut self, now_ns: i64) {
        let window = self.closed[0].map(|b| b.open_time_ns);
        let same = |b: &Option<Bar>| b.map(|b| b.open_time_ns) == window;
        if window.is_none() || !self.closed.iter().all(same) {
            return;
        }
        for (slot, bar) in self.slots.iter_mut().zip(&self.closed) {
            slot.series.push(bar.expect("上面核对过都有"));
        }
        let need = self.spec.warmup_bars as usize;
        if self.slots.iter().all(|s| s.series.len() >= need) {
            self.call_strategy(now_ns);
        }
    }

    /// 成员会变：每个品种各自攒。缺了一个窗口的品种从头攒，所以能交易的品种，
    /// 最近 `warmup_bars` 根一定首尾相接，按下标比较同样不会错位。
    fn step_rolling(&mut self, now_ns: i64) {
        let Some(window) = self.closed.iter().flatten().map(|b| b.open_time_ns).max() else {
            return;
        };
        let period = i64::from(self.spec.bar_minutes) * MINUTE_NS;
        let need = self.spec.warmup_bars as usize;
        let mut dropped = Vec::new();
        for (slot, bar) in self.slots.iter_mut().zip(&self.closed) {
            let broken =
                !slot.series.is_empty() && slot.series.get(0).open_time_ns + period != window;
            if bar.is_none() || broken {
                slot.series.clear();
            }
            if let Some(bar) = bar {
                slot.series.push(*bar);
            }
            let was = std::mem::replace(&mut slot.active, slot.series.len() >= need);
            if was && !slot.active {
                dropped.push(slot.id);
            }
        }
        if self.slots.iter().any(|s| s.active) {
            self.call_strategy(now_ns);
        }
        for id in dropped {
            self.targets.set(id, 0.0);
        }
    }

    fn call_strategy(&mut self, now_ns: i64) {
        let ctx = Context {
            slots: &self.slots,
            now_ns,
        };
        self.strategy.on_bar(&ctx, &mut self.targets);
        for &(id, weight) in &self.targets.items {
            let Some(slot) = self.slots.iter().find(|s| s.id == id) else {
                panic!("策略给品种 {id} 设了目标，但它不在 spec().instruments 里")
            };
            assert!(
                slot.active || weight == 0.0,
                "品种 {id} 现在不能交易（没上线、已下线或还没攒够 K 线），目标只能是 0"
            );
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::abi::{decode_output, encode_input, BarInput};
    use crate::bars::MINUTE_NS;

    /// 两个品种、2 分钟线、回看 2 根。输出：品种 1 = 最新收盘价的十分之一，品种 2 = 负的持仓比例。
    #[derive(Default)]
    struct Toy {
        calls: u32,
    }
    impl Strategy for Toy {
        fn spec(&self) -> Spec {
            Spec {
                instruments: vec![1, 2],
                bar_minutes: 2,
                warmup_bars: 2,
            }
        }
        fn on_bar(&mut self, ctx: &Context, out: &mut Targets) {
            self.calls += 1;
            assert!(ctx.bars(1).len() >= 2 && ctx.bars(2).len() >= 2);
            out.set(1, ctx.bars(1).get(0).close / 10.0);
            out.set(2, -ctx.position_weight(2));
            if ctx.funding_rate(2) > 0.5 {
                out.set(2, 7.0); // 会被截到 1
            }
        }
    }

    fn bar(id: u32, minute: i64, close: f64, funding: f64, position: f64) -> BarInput {
        BarInput {
            instrument_id: id,
            flags: 0,
            open_time_ns: minute * MINUTE_NS,
            open: close,
            high: close,
            low: close,
            close,
            volume: 1.0,
            funding_rate: funding,
            position_weight: position,
            action_ns: 0,
            action_ratio: 0.0,
        }
    }

    fn step(host: &mut Host<Toy>, minute: i64, flags: u32, bars: &[BarInput]) -> Vec<(u32, f64)> {
        let bytes = encode_input((minute + 1) * MINUTE_NS, flags, bars);
        host.input_buffer(bytes.len())[..bytes.len()].copy_from_slice(&bytes);
        decode_output(host.on_bar(bytes.len()))
    }

    #[test]
    fn spec_is_encoded_with_the_abi_version_first() {
        let host = Host::<Toy>::new();
        let words: Vec<u32> = host
            .spec_bytes()
            .chunks(4)
            .map(|c| u32::from_le_bytes(c.try_into().unwrap()))
            .collect();
        assert_eq!(words, vec![abi::ABI_VERSION, 2, 2, 2, 0, 1, 2]);
    }

    #[test]
    fn strategy_runs_only_when_a_bar_closes_and_every_instrument_is_warm() {
        let mut host = Host::<Toy>::new();
        let both = |m: i64, c: f64| [bar(1, m, c, 0.0, 0.0), bar(2, m, c, 0.0, 0.25)];
        assert_eq!(step(&mut host, 0, 0, &both(0, 1.0)), vec![]); // 窗口没收完
        assert_eq!(step(&mut host, 1, 0, &both(1, 2.0)), vec![]); // 第 1 根，还不够 2 根
        assert_eq!(step(&mut host, 2, 0, &both(2, 3.0)), vec![]);
        assert_eq!(host.strategy.calls, 0);
        assert_eq!(
            step(&mut host, 3, 0, &both(3, 4.0)),
            vec![(1, 0.4), (2, -0.25)]
        ); // 第 2 根，开始调用
        assert_eq!(step(&mut host, 4, 0, &both(4, 5.0)), vec![]); // 窗口中间不调用
        assert_eq!(host.strategy.calls, 1);
    }

    #[test]
    fn warmup_flag_runs_the_strategy_but_discards_its_output() {
        let mut host = Host::<Toy>::new();
        for m in 0..4 {
            let out = step(
                &mut host,
                m,
                FLAG_WARMUP,
                &[bar(1, m, 5.0, 0.0, 0.0), bar(2, m, 5.0, 0.0, 0.0)],
            );
            assert_eq!(out, vec![]);
        }
        assert_eq!(host.strategy.calls, 1);
    }

    #[test]
    fn weights_are_clamped() {
        let mut host = Host::<Toy>::new();
        let mut out = vec![];
        for m in 0..4 {
            out = step(
                &mut host,
                m,
                0,
                &[bar(1, m, 99.0, 0.0, 0.0), bar(2, m, 1.0, 0.9, 0.0)],
            );
        }
        assert_eq!(out, vec![(1, 1.0), (2, 1.0)]);
    }

    #[test]
    fn the_next_corporate_action_reaches_the_strategy_and_goes_away() {
        let mut host = Host::<Toy>::new();
        let mut seen = |minute: i64, flags: u32| {
            let mut one = bar(1, minute, 1.0, 0.0, 0.0);
            (one.flags, one.action_ns, one.action_ratio) = (flags, 77, 0.125);
            step(&mut host, minute, 0, &[one]);
            host.slots[0].next_action
        };
        let action = |kind| {
            Some(CorpAction {
                kind,
                at_ns: 77,
                ratio: 0.125,
            })
        };
        assert_eq!(
            seen(0, abi::ACTION_DIVIDEND),
            action(CorpActionKind::Dividend)
        );
        assert_eq!(
            seen(1, abi::ACTION_SPLIT | 4), // 不认识的位不影响
            action(CorpActionKind::Split)
        );
        assert_eq!(seen(2, 4), None); // 过去了就没有了
    }

    #[test]
    fn a_window_missing_for_one_instrument_is_dropped_for_all() {
        let mut host = Host::<Toy>::new();
        for m in 0..8 {
            let one = bar(1, m, m as f64, 0.0, 0.0);
            let two = bar(2, m, m as f64, 0.0, 0.0);
            if m == 5 {
                step(&mut host, m, 0, &[one]); // 品种 2 缺了第 3 个窗口的最后一分钟
                assert_eq!(host.strategy.calls, 1); // 不调用策略
            } else {
                step(&mut host, m, 0, &[one, two]);
            }
        }
        assert_eq!(host.strategy.calls, 2);
        for slot in &host.slots {
            // 两边都是第 4 个和第 2 个窗口，没有错位
            assert_eq!(slot.series.closes().collect::<Vec<_>>(), vec![7.0, 3.0]);
        }
    }

    /// 成员会变：回看 2 根 1 分钟线，给每个能交易的品种同样的仓位。`force` 时给品种 3 硬设目标。
    #[derive(Default)]
    struct Basket {
        force: bool,
    }
    impl Strategy for Basket {
        fn spec(&self) -> Spec {
            Spec {
                instruments: vec![1, 2, 3],
                bar_minutes: 1,
                warmup_bars: 2,
            }
        }
        fn rolling_members(&self) -> bool {
            true
        }
        fn on_bar(&mut self, ctx: &Context, out: &mut Targets) {
            let n = ctx.active_ids().count() as f64;
            for id in ctx.active_ids() {
                let (now, before) = (ctx.bars(id).get(0), ctx.bars(id).get(1));
                assert_eq!(now.open_time_ns + MINUTE_NS, ctx.now_ns()); // 都是同一个窗口
                assert_eq!(before.open_time_ns + MINUTE_NS, now.open_time_ns); // 首尾相接
                out.set(id, 1.0 / n);
            }
            if self.force {
                out.set(3, 0.1);
            }
        }
    }

    fn basket(host: &mut Host<Basket>, minute: i64, ids: &[u32]) -> Vec<(u32, f64)> {
        let bars: Vec<_> = ids.iter().map(|&i| bar(i, minute, 1.0, 0.0, 0.0)).collect();
        let bytes = encode_input((minute + 1) * MINUTE_NS, 0, &bars);
        host.input_buffer(bytes.len())[..bytes.len()].copy_from_slice(&bytes);
        decode_output(host.on_bar(bytes.len()))
    }

    #[test]
    fn members_join_and_leave_one_by_one() {
        let mut host = Host::<Basket>::new();
        assert_eq!(host.spec_bytes()[16], 1); // 声明里带着标志
        let h = &mut host;
        assert_eq!(basket(h, 0, &[1]), vec![]);
        assert_eq!(basket(h, 1, &[1]), vec![(1, 1.0)]); // 只有一个在线也开始
        assert_eq!(basket(h, 2, &[1, 2]), vec![(1, 1.0)]); // 新来的还没攒够
        assert_eq!(basket(h, 3, &[2, 1]), vec![(1, 0.5), (2, 0.5)]); // 输入的顺序不影响
        assert_eq!(basket(h, 4, &[1]), vec![(1, 1.0), (2, 0.0)]); // 下线：目标归零，只报一次
        assert_eq!(basket(h, 5, &[1, 2]), vec![(1, 1.0)]); // 回来以后从头攒
        assert_eq!(basket(h, 6, &[1, 2]), vec![(1, 0.5), (2, 0.5)]);
        // 所有品种一起断了一分钟：都从头攒，没有品种能交易时也要把目标归零
        assert_eq!(basket(h, 8, &[1, 2]), vec![(1, 0.0), (2, 0.0)]);
        assert_eq!(basket(h, 9, &[1, 2]), vec![(1, 0.5), (2, 0.5)]);
    }

    #[test]
    #[should_panic(expected = "品种 3 现在不能交易")]
    fn a_target_on_an_inactive_member_panics() {
        let mut host = Host::<Basket>::new();
        host.strategy.force = true;
        basket(&mut host, 0, &[1]);
        basket(&mut host, 1, &[1]);
    }

    #[test]
    #[should_panic(expected = "对不上")]
    fn malformed_input_length_panics() {
        let mut host = Host::<Toy>::new();
        let bytes = encode_input(0, 0, &[bar(1, 0, 1.0, 0.0, 0.0)]);
        host.input_buffer(bytes.len())[..bytes.len()].copy_from_slice(&bytes);
        host.on_bar(bytes.len() - 8);
    }

    #[test]
    #[should_panic(expected = "品种 9 不在")]
    fn unknown_instrument_in_input_panics() {
        let mut host = Host::<Toy>::new();
        step(&mut host, 0, 0, &[bar(9, 0, 1.0, 0.0, 0.0)]);
    }

    #[test]
    fn panic_text_is_recorded_with_a_length_prefix_and_never_splits_a_character() {
        record_panic("出错了");
        let read = || {
            let buf = PANIC_BUF.lock().unwrap_or_else(|e| e.into_inner());
            let len = u32::from_le_bytes(buf[..4].try_into().unwrap()) as usize;
            String::from_utf8(buf[4..4 + len].to_vec()).unwrap()
        };
        assert_eq!(read(), "出错了");
        record_panic(&"错".repeat(400)); // 1200 字节，超过上限
        assert_eq!(read(), "错".repeat(341)); // 1023 字节：再多一个字就超了
    }
}
