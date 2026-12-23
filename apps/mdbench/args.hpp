#pragma once

// 几个小工具共用的命令行：--名字 值，加上不带横线的文件名。不认识的一律报错。

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace quant::mdbench {

class Args {
public:
    Args(int argc, char** argv, int from) : all_(argv + from, argv + argc) {}

    bool flag(const std::string& name) {
        for (std::size_t i = 0; i < all_.size(); ++i)
            if (all_[i] == name)
                return used_.insert(i).second;
        return false;
    }
    std::string text(const std::string& name, const std::string& fallback) {
        for (std::size_t i = 0; i < all_.size(); ++i)
            if (all_[i] == name) {
                if (i + 1 == all_.size())
                    throw std::invalid_argument(name + " 后面缺一个值");
                used_.insert({i, i + 1});
                return all_[i + 1];
            }
        return fallback;
    }
    std::int64_t integer(const std::string& name, std::int64_t fallback, std::int64_t lo,
                         std::int64_t hi) {
        const std::string s = text(name, std::to_string(fallback));
        std::int64_t v = 0;
        const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
        if (ec != std::errc{} || end != s.data() + s.size() || v < lo || v > hi)
            throw std::invalid_argument(name + " 要是 " + std::to_string(lo) + " 到 " +
                                        std::to_string(hi) + " 之间的整数");
        return v;
    }
    // 剩下的，都当成文件名。选项要先全部取完。
    std::vector<std::string> rest() const {
        std::vector<std::string> out;
        for (std::size_t i = 0; i < all_.size(); ++i)
            if (!used_.contains(i)) {
                if (all_[i].starts_with("--"))
                    throw std::invalid_argument("不认识的参数 " + all_[i]);
                out.push_back(all_[i]);
            }
        return out;
    }

private:
    std::vector<std::string> all_;
    std::set<std::size_t> used_;
};

inline std::vector<std::string> split(std::string_view list) {
    std::vector<std::string> out;
    while (!list.empty()) {
        const std::size_t end = std::min(list.find(','), list.size());
        if (end > 0)
            out.emplace_back(list.substr(0, end));
        list.remove_prefix(std::min(end + 1, list.size()));
    }
    return out;
}

} // namespace quant::mdbench
