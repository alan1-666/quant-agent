#include "quant/core/colfile.hpp"

#include "quant/core/build.hpp"

#include <algorithm>
#include <fcntl.h>
#include <fstream>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace quant::core {
namespace {

constexpr int kFormat = 1;
constexpr std::size_t kWidth = 8; // 两种类型都是 8 字节
static_assert(sizeof(double) == kWidth && sizeof(std::int64_t) == kWidth);

[[noreturn]] void fail(const std::filesystem::path& path, const std::string& what) {
    throw std::runtime_error("列文件 " + path.string() + "：" + what);
}

// 列名会拼进文件路径，所以只放行最简单的字符，顺带挡住 "../" 这类路径。
bool valid_name(std::string_view name) {
    return !name.empty() && std::ranges::all_of(name, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    });
}

std::filesystem::path column_path(const std::filesystem::path& dir, std::string_view name) {
    return dir / (std::string(name) + ".bin");
}

} // namespace

DatasetWriter::DatasetWriter(std::filesystem::path dir) : dir_(std::move(dir)) {
    std::filesystem::create_directories(dir_);
}

void DatasetWriter::add(std::string_view name, std::span<const std::int64_t> values) {
    add_bytes(name, "i64", values.data(), values.size());
}

void DatasetWriter::add(std::string_view name, std::span<const double> values) {
    add_bytes(name, "f64", values.data(), values.size());
}

void DatasetWriter::add_bytes(std::string_view name, const char* type, const void* data,
                              std::size_t rows) {
    if (!valid_name(name))
        fail(dir_, "列名不合法：" + std::string(name));
    if (std::ranges::any_of(columns_, [&](const auto& c) { return c.first == name; }))
        fail(dir_, "列名重复：" + std::string(name));
    if (!columns_.empty() && rows != rows_)
        fail(dir_, "各列行数不一致：" + std::string(name));
    auto path = column_path(dir_, name);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(static_cast<const char*>(data), static_cast<std::streamsize>(rows * kWidth));
    out.close();
    if (!out)
        fail(path, "写入失败");
    rows_ = rows;
    columns_.emplace_back(name, type);
}

void DatasetWriter::finish() {
    nlohmann::ordered_json meta;
    meta["format"] = kFormat;
    meta["rows"] = rows_;
    meta["columns"] = nlohmann::ordered_json::array();
    for (const auto& [name, type] : columns_)
        meta["columns"].push_back({{"name", name}, {"type", type}});
    auto path = dir_ / "meta.json";
    std::ofstream out(path, std::ios::trunc);
    out << meta.dump() << '\n';
    out.close();
    if (!out)
        fail(path, "写入失败");
}

Dataset::Dataset(const std::filesystem::path& dir) {
    auto meta_path = dir / "meta.json";
    std::ifstream in(meta_path);
    if (!in)
        fail(meta_path, "打不开（数据集不存在，或者没写完）");
    nlohmann::json meta;
    try {
        meta = nlohmann::json::parse(in);
        if (meta.at("format").get<int>() != kFormat)
            fail(meta_path, "不认识的格式版本");
        rows_ = meta.at("rows").get<std::size_t>();
        for (const auto& c : meta.at("columns"))
            columns_.push_back(
                {c.at("name").get<std::string>(), c.at("type").get<std::string>(), nullptr});
    } catch (const nlohmann::json::exception& e) {
        fail(meta_path, std::string("内容不对：") + e.what());
    }
    try {
        for (auto& column : columns_) {
            if (!valid_name(column.name) || (column.type != "i64" && column.type != "f64"))
                fail(meta_path, "列定义不合法：" + column.name);
            auto path = column_path(dir, column.name);
            int fd = ::open(path.c_str(), O_RDONLY);
            if (fd < 0)
                fail(path, "打不开");
            struct stat st{};
            bool sized =
                ::fstat(fd, &st) == 0 && static_cast<std::size_t>(st.st_size) == rows_ * kWidth;
            void* data = nullptr;
            if (sized && rows_ > 0) // 长度为 0 的文件不能映射
                data = ::mmap(nullptr, rows_ * kWidth, PROT_READ, MAP_PRIVATE, fd, 0);
            ::close(fd); // 映射建立后不再需要文件描述符
            if (!sized)
                fail(path, "文件大小和行数对不上");
            if (data == MAP_FAILED)
                fail(path, "mmap 失败");
            column.data = data;
        }
    } catch (...) {
        unmap(); // 构造函数抛异常时不会调析构，已经映射的要自己收
        throw;
    }
}

Dataset::~Dataset() {
    unmap();
}

Dataset::Dataset(Dataset&& other) noexcept
    : rows_(std::exchange(other.rows_, 0)), columns_(std::move(other.columns_)) {
    other.columns_.clear();
}

Dataset& Dataset::operator=(Dataset&& other) noexcept {
    if (this != &other) {
        unmap();
        rows_ = std::exchange(other.rows_, 0);
        columns_ = std::move(other.columns_);
        other.columns_.clear();
    }
    return *this;
}

void Dataset::unmap() noexcept {
    for (auto& column : columns_)
        if (column.data != nullptr)
            ::munmap(column.data, rows_ * kWidth);
    columns_.clear();
}

bool Dataset::has(std::string_view name) const {
    return std::ranges::any_of(columns_, [&](const Column& c) { return c.name == name; });
}

const Dataset::Column& Dataset::find(std::string_view name, std::string_view type) const {
    for (const auto& column : columns_)
        if (column.name == name) {
            if (column.type != type)
                throw std::runtime_error("列 " + column.name + " 的类型是 " + column.type);
            return column;
        }
    throw std::runtime_error("没有这一列：" + std::string(name));
}

std::span<const std::int64_t> Dataset::i64(std::string_view name) const {
    return {static_cast<const std::int64_t*>(find(name, "i64").data), rows_};
}

std::span<const double> Dataset::f64(std::string_view name) const {
    return {static_cast<const double*>(find(name, "f64").data), rows_};
}

} // namespace quant::core
