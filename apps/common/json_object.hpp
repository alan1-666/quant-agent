#pragma once

// 读配置用的 JSON 对象：不认识的字段、类型不对、范围不对，一律抛 std::invalid_argument。
// 报错只说是哪个字段，不带原文：配置里可能有凭证。

#include <climits>
#include <cstdint>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "quant/core/fixed.hpp"

namespace quant::app {

[[noreturn]] inline void bad_config(const std::string& where, const std::string& why) {
    throw std::invalid_argument("配置 " + where + "：" + why);
}

// 一个 JSON 对象，取过的字段记下来，最后有剩的就是写错了名字。
class JsonObject {
public:
    JsonObject(const nlohmann::json& j, std::string where) : j_(j), where_(std::move(where)) {
        if (!j.is_object())
            bad_config(where_, "应该是对象");
    }
    const nlohmann::json* find(const char* key) {
        seen_.insert(key);
        auto it = j_.find(key);
        return it == j_.end() ? nullptr : &*it;
    }
    const nlohmann::json& need(const char* key) {
        const nlohmann::json* v = find(key);
        if (!v)
            bad_config(at(key), "没有写");
        return *v;
    }
    std::string text(const char* key) {
        const nlohmann::json& v = need(key);
        if (!v.is_string() || v.get_ref<const std::string&>().empty())
            bad_config(at(key), "应该是非空的字符串");
        return v;
    }
    void integer(const char* key, std::int64_t& out, std::int64_t lo, std::int64_t hi) {
        const nlohmann::json* v = find(key);
        if (!v)
            return;
        // 无符号的大数转成 int64 会变负，先比范围
        if (!v->is_number_integer() ||
            (v->is_number_unsigned() && v->get<std::uint64_t>() > std::uint64_t{INT64_MAX}))
            bad_config(at(key), "应该是整数");
        const auto n = v->get<std::int64_t>();
        if (n < lo || n > hi)
            bad_config(at(key),
                       "要在 " + std::to_string(lo) + " 到 " + std::to_string(hi) + " 之间");
        out = n;
    }
    std::int64_t integer(const char* key, std::int64_t lo, std::int64_t hi) {
        need(key);
        std::int64_t v = 0;
        integer(key, v, lo, hi);
        return v;
    }
    // 十进制字符串，8 位小数，正数。金额和比例都用它。
    void fixed(const char* key, std::int64_t& out) {
        const nlohmann::json* v = find(key);
        if (!v)
            return;
        std::optional<std::int64_t> n;
        if (v->is_string())
            n = core::parse_fixed(v->get_ref<const std::string&>(), core::kMoneyExp);
        if (!n || *n <= 0)
            bad_config(at(key), "应该是写成字符串的正数，最多 8 位小数");
        out = *n;
    }
    void boolean(const char* key, bool& out) {
        const nlohmann::json* v = find(key);
        if (!v)
            return;
        if (!v->is_boolean())
            bad_config(at(key), "应该是 true 或 false");
        out = *v;
    }
    std::string at(const std::string& key) const { return where_ + "." + key; }
    void done() const {
        for (const auto& [key, value] : j_.items())
            if (!seen_.contains(key))
                bad_config(at(key), "不认识这个字段");
    }

private:
    const nlohmann::json& j_;
    std::string where_;
    std::set<std::string> seen_;
};

} // namespace quant::app
