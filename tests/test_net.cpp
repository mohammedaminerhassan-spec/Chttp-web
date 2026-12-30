#include "chttp/net.hpp"
#include <cstdlib>
#include <atomic>
#include <cstdio>
#include <thread>
#include <sys/socket.h>

using namespace chttp;

int main() {
    int fds[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds)) return 10;
    TcpSocket writer(fds[0]), reader(fds[1]);
    char prefix[] = "abc", body[] = "def", a[2], b[4];
    iovec out[]{{nullptr, 0}, {prefix, 3}, {body, 3}};
    iovec in[]{{a, 2}, {b, 4}};
    std::size_t n = 0;
    if (reader.recvv_some(in, n) != IoResult::WouldBlock || n) return 11;
    if (writer.sendv_some(out, n) != IoResult::Ok || n != 6) return 12;
    if (reader.recvv_some(in, n) != IoResult::Ok || n != 6 ||
        std::string_view(a, 2) != "ab" || std::string_view(b, 4) != "cdef") return 13;
    writer.close();
    if (reader.recvv_some(in, n) != IoResult::Eof || n) return 14;
    if (reader.recvv_some({}, n) != IoResult::Error) return 15;

    EventLoop loop(8);
    std::atomic<unsigned> count{0};
    const auto increment = [](void* p) noexcept { ++*static_cast<std::atomic<unsigned>*>(p); };
    if (loop.post(nullptr) || loop.active_fds()) return 1;
    for (unsigned i = 0; i < EventLoop::kMaxPendingTasks; ++i)
        if (!loop.post(increment, &count)) return 2;
    if (loop.post(increment, &count) || loop.poll_once(100) != 1 ||
        count != EventLoop::kMaxPendingTasks) return 3;

    count = 0;
    std::thread owner([&] { loop.run(); });
    while (!loop.is_running()) std::this_thread::yield();
    std::thread producers[4];
    std::atomic<bool> failed{false};
    for (auto& t : producers) t = std::thread([&] {
        for (int i = 0; i < 500; ++i)
            if (!loop.post(increment, &count)) failed = true;
    });
    for (auto& t : producers) t.join();
    struct Context { EventLoop* loop; std::thread::id owner; } context{&loop, owner.get_id()};
    if (!loop.post([](void* p) noexcept {
        auto& c = *static_cast<Context*>(p);
        if (std::this_thread::get_id() != c.owner ||
            !c.loop->post([](void* arg) noexcept { static_cast<EventLoop*>(arg)->stop(); }, c.loop))
            std::abort();
    }, &context)) std::abort();
    owner.join();
    if (failed || count != 2000 || loop.active_fds()) return 4;
    std::puts("network tests passed");
}
