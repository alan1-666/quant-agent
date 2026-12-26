//! 宿主（C++）和策略模块（wasm）之间的二进制约定。**只在这里定义。**
//!
//! 模块导出四个函数，没有任何导入：
//!
//! | 函数 | 返回 | 含义 |
//! |---|---|---|
//! | `qs_spec()` | 地址 | [`SpecHeader`]，后面跟 `n_instruments` 个 u32 品种编号 |
//! | `qs_input(bytes)` | 地址 | 一块至少 `bytes` 字节的缓冲区，宿主把输入写进去。地址一直有效，直到宿主再调一次 `qs_input`；宿主只在需要更大的缓冲区时才再调 |
//! | `qs_on_bar(len)` | 地址 | 处理缓冲区里的 `len` 字节输入，返回 [`OutputHeader`]，后面跟 `n_targets` 个 [`Target`] |
//! | `qs_panic_buf()` | 地址 | u32 长度，后面跟 panic 信息的 UTF-8 字节。模块 trap 之后宿主来读 |
//!
//! `qs_on_bar` 的输入是 [`InputHeader`]，后面跟 `n_bars` 个 [`BarInput`]：这一分钟刚收盘的 1 分钟 K 线，
//! 每个品种最多一根。
//!
//! 所有整数和浮点数都是小端，结构体按 8 字节对齐、没有隐式填充。
//! Rust 这边按字段偏移逐个读写，不做指针转换；下面的断言把大小和偏移钉死，
//! C++ 那边用同一组数字断言。改任何一个字段都要两边一起改，并把 [`ABI_VERSION`] 加一。

use core::mem::{offset_of, size_of};

/// 宿主加载模块时核对，不一致就拒绝加载。
pub const ABI_VERSION: u32 = 3;

/// [`InputHeader::flags`]：正在预热。策略照常更新内部状态，但这次的输出会被丢弃。
pub const FLAG_WARMUP: u32 = 1;

/// [`BarInput::flags`] 的低 2 位：下一件公司行动是哪一种，0 是没有。
/// 其余的位现在都是 0，留给以后加状态，SDK 不看。
pub const ACTION_MASK: u32 = 3;
pub const ACTION_DIVIDEND: u32 = 1;
pub const ACTION_SPLIT: u32 = 2;

/// [`SpecHeader::flags`]：成员会变，见 [`crate::Strategy::rolling_members`]。
pub const FLAG_ROLLING: u32 = 1;

#[repr(C)]
pub struct SpecHeader {
    pub abi_version: u32,
    /// 策略用几分钟的 K 线，由 1 分钟线合成。
    pub bar_minutes: u32,
    /// 每个品种攒够这么多根 K 线之后，才开始调用策略。
    pub warmup_bars: u32,
    pub n_instruments: u32,
    pub flags: u32,
}

#[repr(C)]
pub struct InputHeader {
    /// 这一分钟收盘的时刻，纳秒。回测里是模拟时钟，实盘是事件时间。
    pub now_ns: i64,
    pub n_bars: u32,
    pub flags: u32,
}

#[repr(C)]
pub struct BarInput {
    pub instrument_id: u32,
    pub flags: u32,
    /// 这根 1 分钟线的开始时刻，纳秒，必须是整分钟。
    pub open_time_ns: i64,
    /// 股票合约的价格和成交量是宿主按分红、拆股换算过的，前后连得上。其他品种就是成交价。
    pub open: f64,
    pub high: f64,
    pub low: f64,
    pub close: f64,
    pub volume: f64,
    pub funding_rate: f64,
    /// 当前实际持仓占本策略资金的比例。
    pub position_weight: f64,
    /// 下一件已经公布、还没生效的公司行动什么时候生效，纳秒。没有就是 0。
    pub action_ns: i64,
    /// 它的比例，见 [`crate::CorpAction::ratio`]。没有就是 0。
    pub action_ratio: f64,
}

#[repr(C)]
pub struct OutputHeader {
    /// 0 表示这次没有新目标，宿主沿用上一次的。
    pub n_targets: u32,
    pub reserved: u32,
}

#[repr(C)]
pub struct Target {
    pub instrument_id: u32,
    pub reserved: u32,
    /// 目标仓位占本策略资金的比例，范围 [-1, 1]。
    pub weight: f64,
}

const _: () = {
    assert!(size_of::<SpecHeader>() == 20);
    assert!(offset_of!(SpecHeader, n_instruments) == 12 && offset_of!(SpecHeader, flags) == 16);

    assert!(size_of::<InputHeader>() == 16);
    assert!(offset_of!(InputHeader, n_bars) == 8 && offset_of!(InputHeader, flags) == 12);

    assert!(size_of::<BarInput>() == 88);
    assert!(offset_of!(BarInput, flags) == 4 && offset_of!(BarInput, open_time_ns) == 8);
    assert!(offset_of!(BarInput, open) == 16 && offset_of!(BarInput, close) == 40);
    assert!(offset_of!(BarInput, volume) == 48 && offset_of!(BarInput, funding_rate) == 56);
    assert!(offset_of!(BarInput, position_weight) == 64);
    assert!(offset_of!(BarInput, action_ns) == 72 && offset_of!(BarInput, action_ratio) == 80);

    assert!(size_of::<OutputHeader>() == 8);
    assert!(size_of::<Target>() == 16 && offset_of!(Target, weight) == 8);
};

pub(crate) const SPEC_HEADER: usize = size_of::<SpecHeader>();
pub(crate) const INPUT_HEADER: usize = size_of::<InputHeader>();
pub(crate) const BAR_INPUT: usize = size_of::<BarInput>();

// ---- 按偏移读写小端数。越界会 panic，信息里带偏移。----

fn take<const N: usize>(bytes: &[u8], at: usize) -> [u8; N] {
    match bytes.get(at..at + N) {
        Some(s) => s.try_into().expect("长度已核对"),
        None => panic!("输入太短：要读 {at}..{}，只有 {} 字节", at + N, bytes.len()),
    }
}
pub(crate) fn u32_at(bytes: &[u8], at: usize) -> u32 {
    u32::from_le_bytes(take(bytes, at))
}
pub(crate) fn i64_at(bytes: &[u8], at: usize) -> i64 {
    i64::from_le_bytes(take(bytes, at))
}
pub(crate) fn f64_at(bytes: &[u8], at: usize) -> f64 {
    f64::from_le_bytes(take(bytes, at))
}

/// 把一分钟的输入编码成字节。宿主是 C++ 写的，这个函数给 Rust 这边的测试用，也是格式的参考实现。
pub fn encode_input(now_ns: i64, flags: u32, bars: &[BarInput]) -> Vec<u8> {
    let mut out = Vec::with_capacity(INPUT_HEADER + bars.len() * BAR_INPUT);
    out.extend_from_slice(&now_ns.to_le_bytes());
    out.extend_from_slice(&(bars.len() as u32).to_le_bytes());
    out.extend_from_slice(&flags.to_le_bytes());
    for b in bars {
        out.extend_from_slice(&b.instrument_id.to_le_bytes());
        out.extend_from_slice(&b.flags.to_le_bytes());
        out.extend_from_slice(&b.open_time_ns.to_le_bytes());
        for v in [
            b.open,
            b.high,
            b.low,
            b.close,
            b.volume,
            b.funding_rate,
            b.position_weight,
        ] {
            out.extend_from_slice(&v.to_le_bytes());
        }
        out.extend_from_slice(&b.action_ns.to_le_bytes());
        out.extend_from_slice(&b.action_ratio.to_le_bytes());
    }
    out
}

/// 解码 `qs_on_bar` 的输出，给测试用。
pub fn decode_output(bytes: &[u8]) -> Vec<(u32, f64)> {
    let n = u32_at(bytes, 0) as usize;
    (0..n)
        .map(|i| {
            let at = size_of::<OutputHeader>() + i * size_of::<Target>();
            (
                u32_at(bytes, at),
                f64_at(bytes, at + offset_of!(Target, weight)),
            )
        })
        .collect()
}
