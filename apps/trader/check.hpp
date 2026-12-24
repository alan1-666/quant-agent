#pragma once

// trader --check：部署前看一眼配置能不能用。不联网，不改任何文件，正在跑的进程不受影响。

#include <cstdint>
#include <string>

#include "config.hpp"

namespace quant::trader {

// 会让进程起不来的，抛异常：配置写错、凭证读不了、存盘读不懂、目录和流水文件写不进去。
// 上次还在用的账户（loaded.json），按现在的配置接管不了或者平不掉的，也抛：手里可能有仓位，
// 换完再发现就晚了，那时别的账户已经在下单，退回旧版本也没用，配置还是这一份。
// 查不到的有两种：端口被占；Uniswap 交易流水的内容坏了。
// 部署时旧进程往往还在跑，流水和端口都在它手里，这里不去碰。
// 返回场所、账户、策略的清单。单个策略加载不了不算起不来，写在清单里：
// 真的启动时也是这样，只不加载那一个。
std::string check(const Config& config, std::int64_t now_ns);

} // namespace quant::trader
