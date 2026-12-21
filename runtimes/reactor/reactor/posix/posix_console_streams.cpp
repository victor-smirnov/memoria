#include <memoria/reactor/console_streams.hpp>
#include <memoria/reactor/reactor.hpp>

#include <unistd.h>

namespace memoria {
namespace reactor {

Expected<size_t> ConsoleInputStream::read(uint8_t* data, size_t size)
{
    auto [result, err] = engine().run_in_thread_pool([&]{
        ssize_t result0 = ::read(fd_, data, size);
        return std::make_pair(result0, result0 < 0 ? errno : 0);
    });

    if (result < 0) {
        return make_io_error(err, "can't read from console fd {}", fd_);
    }

    return static_cast<size_t>(result);
}

Expected<size_t> ConsoleOutputStream::write(const uint8_t* data, size_t size)
{
    if (size == 0 || ext_closed_) {
        return 0;
    }

    auto [total, err] = engine().run_in_thread_pool([&]{
        size_t total{};
        while (total < size)
        {
            ssize_t result0 = ::write(fd_, data + total, size - total);
            if (result0 < 0)
            {
                if (errno == EINTR) {
                    continue;
                }
                return std::make_pair(total, errno);
            }

            total += result0;
        }

        return std::make_pair(total, 0);
    });

    if (err) {
        return make_io_error(err, "can't write {} bytes to console fd {} ({} written)", size, fd_, total);
    }

    return total;
}

Expected<void> ConsoleOutputStream::flush() {
    return {};
}

}}
