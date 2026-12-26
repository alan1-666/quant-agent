//! 策略 SDK：策略接口、K 线合成、数学函数，以及策略模块和宿主之间的二进制约定。
//!
//! 写策略只需要实现 [`Strategy`]。SDK 不碰时间、文件和网络，编到 `wasm32-unknown-unknown`
//! 之后模块没有任何导入。

pub mod abi;
pub mod bars;
pub mod host;
pub mod math;
mod strategy;

pub use bars::{Bar, BarSeries};
pub use strategy::{Context, CorpAction, CorpActionKind, InstrumentId, Spec, Strategy, Targets};

/// 把一个策略类型导出成 wasm 模块的四个函数（见 [`abi`]）。
///
/// 只在固定的外壳 crate 里调用一次。和线性内存打交道的不安全代码全在这里：
/// 把模块内部缓冲区的地址交给宿主。模块是单线程的，所以用一个全局的宿主对象。
#[macro_export]
macro_rules! export_strategy {
    ($strategy:ty) => {
        static mut HOST: Option<$crate::host::Host<$strategy>> = None;

        fn host() -> &'static mut $crate::host::Host<$strategy> {
            // 安全性：wasm 模块没有线程，导出函数也不会重入，所以同一时刻只有一个引用。
            unsafe {
                (*::core::ptr::addr_of_mut!(HOST)).get_or_insert_with($crate::host::Host::new)
            }
        }

        #[no_mangle]
        pub extern "C" fn qs_spec() -> u32 {
            host().spec_bytes().as_ptr() as u32
        }

        #[no_mangle]
        pub extern "C" fn qs_input(bytes: u32) -> u32 {
            host().input_buffer(bytes as usize).as_mut_ptr() as u32
        }

        #[no_mangle]
        pub extern "C" fn qs_on_bar(len: u32) -> u32 {
            host().on_bar(len as usize).as_ptr() as u32
        }

        #[no_mangle]
        pub extern "C" fn qs_panic_buf() -> u32 {
            $crate::host::panic_buf_ptr() as u32
        }
    };
}
