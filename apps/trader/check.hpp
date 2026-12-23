#pragma once

// trader --check：部署前看一眼配置能不能用。不联网，不改任何文件，正在跑的进程不受影响。

#include <cstdint>
#include <string>

#include "config.hpp"

namespace quant::trader {

// 会让进程起不来的，抛异常：配置写错、凭证读不了、存盘读不懂、目录写不进去。
// 返回场所、账户、策略的清单。单个策略加载不了不算起不来，写在清单里：
// 真的启动时也是这样，只不加载那一个。
std::string check(const Config& config, std::int64_t now_ns);

} // namespace quant::trader
