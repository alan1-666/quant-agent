//! 策略 SDK。接口、指标和 ABI 在 P0 的第 0.3 步加进来，这里先只有骨架。
//!
//! 约定：不依赖标准库里取时间、读文件、联网的部分，保证能编到 `wasm32-unknown-unknown`，
//! 而且编出来的模块没有任何导入。
#![no_std]

/// ABI 版本。宿主加载模块时核对，不一致就拒绝加载。
pub const ABI_VERSION: u32 = 0;

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn abi_version_is_defined() {
        assert_eq!(ABI_VERSION, 0);
    }
}
