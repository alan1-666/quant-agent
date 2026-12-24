#pragma once

// 列文件：回测的输入和输出格式。一个数据集是一个目录：
//
//   meta.json     {"format":1,"rows":N,"columns":[{"name":"open_time","type":"i64"},…]}
//   <列名>.bin    N 个 8 字节的值，小端，原样排列。类型只有 i64 和 f64 两种
//
// C++ 用 mmap 读，不拷贝；Python 用 numpy.memmap 读写同一份文件。
// 这样 C++ 一侧不需要 Parquet 和 Arrow（架构文档 §2.2）。
// 读写是冷路径，出错抛 std::runtime_error，信息里带路径。

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace quant::core {

class DatasetWriter {
public:
    // 目录不存在就创建。
    explicit DatasetWriter(std::filesystem::path dir);

    // 列名只能用小写字母、数字和下划线。各列行数必须相同。
    void add(std::string_view name, std::span<const std::int64_t> values);
    void add(std::string_view name, std::span<const double> values);

    // 最后才写 meta.json：没有它的目录读不出来，所以写到一半崩溃不会留下看似完整的数据集。
    void finish();

private:
    void add_bytes(std::string_view name, const char* type, const void* data, std::size_t rows);

    std::filesystem::path dir_;
    std::vector<std::pair<std::string, std::string>> columns_; // 列名, 类型
    std::size_t rows_ = 0;
};

class Dataset {
public:
    explicit Dataset(const std::filesystem::path& dir);
    ~Dataset();
    Dataset(Dataset&& other) noexcept;
    Dataset& operator=(Dataset&& other) noexcept;
    Dataset(const Dataset&) = delete;
    Dataset& operator=(const Dataset&) = delete;

    std::size_t rows() const { return rows_; }
    bool has(std::string_view name) const;

    // 返回的视图直接指向映射的文件，Dataset 析构或被移动后失效。列不存在或类型不对就抛异常。
    std::span<const std::int64_t> i64(std::string_view name) const;
    std::span<const double> f64(std::string_view name) const;

private:
    struct Column {
        std::string name;
        std::string type;
        void* data = nullptr; // rows_ 为 0 时是空指针
    };
    const Column& find(std::string_view name, std::string_view type) const;
    void unmap() noexcept;

    std::size_t rows_ = 0;
    std::vector<Column> columns_;
};

} // namespace quant::core
