// 没有 libFuzzer 时（Apple 自带的 clang）用的替身：先喂语料目录里的每个文件，再对它们做随机改动。
// 用法：<程序> <语料目录> [秒数]。真正的长时间 fuzz 在 Linux 上用 libFuzzer 跑。
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size);

int main(int argc, char** argv) {
    std::vector<std::vector<std::uint8_t>> corpus{{}};
    if (argc > 1)
        for (const auto& e : std::filesystem::directory_iterator(argv[1])) {
            std::ifstream in(e.path(), std::ios::binary);
            corpus.emplace_back(std::istreambuf_iterator<char>(in),
                                std::istreambuf_iterator<char>());
        }
    for (const auto& c : corpus)
        LLVMFuzzerTestOneInput(c.data(), c.size());
    double seconds = argc > 2 ? std::atof(argv[2]) : 2;
    std::mt19937_64 rng(20261223);
    auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    std::size_t runs = corpus.size();
    while (std::chrono::steady_clock::now() < end) {
        auto x = corpus[rng() % corpus.size()];
        for (std::size_t k = 1 + rng() % 8; k > 0; --k) {
            std::size_t at = x.empty() ? 0 : rng() % x.size();
            switch (rng() % 5) {
            case 0: // 改一个字节
                if (!x.empty())
                    x[at] = static_cast<std::uint8_t>(rng());
                break;
            case 1: // 插一个字节
                x.insert(x.begin() + static_cast<std::ptrdiff_t>(at),
                         static_cast<std::uint8_t>(rng()));
                break;
            case 2: // 截断
                x.resize(at);
                break;
            case 3: // 删一段
                x.erase(x.begin() + static_cast<std::ptrdiff_t>(at),
                        x.begin() + static_cast<std::ptrdiff_t>(
                                        std::min<std::size_t>(x.size(), at + 1 + rng() % 16)));
                break;
            default: { // 接上另一份的后半段
                const auto& y = corpus[rng() % corpus.size()];
                if (!y.empty())
                    x.insert(x.end(), y.begin() + static_cast<std::ptrdiff_t>(rng() % y.size()),
                             y.end());
            }
            }
        }
        LLVMFuzzerTestOneInput(x.data(), x.size());
        ++runs;
    }
    std::printf("%zu 次，没有崩溃\n", runs);
}
