#pragma once

// 从别的线程往 io 线程投递一个函数。
//
// asio 只给 io 线程自己留着用过的内存；核心线程来投递时，每条命令都要向系统要一块。
// 这里换成池子：io 线程用完还回来，下一条接着用，热身之后不再向系统要（路线图 X5）。
// 池子里有一把锁，只在取和还的那几十纳秒里占着。

#include <cstddef>
#include <memory_resource>
#include <utility>

#include <boost/asio/bind_allocator.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>

namespace quant::venues {

// 要声明在 io_context 前面：没跑到的函数在 io_context 析构时才还内存。
class Poster {
public:
    template <class F> void operator()(boost::asio::io_context& io, F fn) {
        boost::asio::post(
            io, boost::asio::bind_allocator(std::pmr::polymorphic_allocator<std::byte>(&pool_),
                                            std::move(fn)));
    }

private:
    std::pmr::synchronized_pool_resource pool_;
};

} // namespace quant::venues
