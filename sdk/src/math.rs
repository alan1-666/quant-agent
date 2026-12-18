//! 数学函数。统一走纯 Rust 的 `libm`，不调系统库，所以同样的输入在任何机器、
//! 在本机单测和 wasm 里，结果逐位相同。策略里不要直接用 `f64::ln` 这类方法。

pub fn sqrt(x: f64) -> f64 {
    libm::sqrt(x)
}
pub fn ln(x: f64) -> f64 {
    libm::log(x)
}
pub fn exp(x: f64) -> f64 {
    libm::exp(x)
}
pub fn pow(x: f64, y: f64) -> f64 {
    libm::pow(x, y)
}

/// 平均值。空的返回 0。
pub fn mean(values: &[f64]) -> f64 {
    if values.is_empty() {
        return 0.0;
    }
    values.iter().sum::<f64>() / values.len() as f64
}

/// 样本标准差（除以 n − 1）。少于两个值返回 0。
pub fn stddev(values: &[f64]) -> f64 {
    if values.len() < 2 {
        return 0.0;
    }
    let m = mean(values);
    let sum_sq: f64 = values.iter().map(|v| (v - m) * (v - m)).sum();
    sqrt(sum_sq / (values.len() - 1) as f64)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn mean_and_stddev_match_hand_computed_values() {
        assert_eq!(mean(&[]), 0.0);
        assert_eq!(mean(&[1.0, 2.0, 3.0, 4.0]), 2.5);
        assert_eq!(stddev(&[5.0]), 0.0);
        // 2, 4, 4, 4, 5, 5, 7, 9：均值 5，离差平方和 32，样本方差 32/7
        assert_eq!(
            stddev(&[2.0, 4.0, 4.0, 4.0, 5.0, 5.0, 7.0, 9.0]),
            sqrt(32.0 / 7.0)
        );
    }

    #[test]
    fn elementary_functions_are_the_libm_ones() {
        assert_eq!(sqrt(4.0), 2.0);
        assert_eq!(ln(1.0), 0.0);
        assert_eq!(exp(0.0), 1.0);
        assert_eq!(pow(2.0, 10.0), 1024.0);
    }
}
