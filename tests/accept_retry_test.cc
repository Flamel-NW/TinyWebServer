#include <cerrno>
#include <chrono>
#include <fstream>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/socket.h>

// 仅测试程序链接这些包装器。所有调用都由事件循环线程执行。
namespace {
unsigned long long waits = 0;
int listener_fd = -1;

bool inject_error(std::ifstream& steps) {
    int error;
    if (!(steps >> error) || !error)
        return false;
    using namespace std::chrono;
    static std::ofstream attempts("accept.attempts");
    attempts << duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count()
             << ' ' << waits << ' ' << error << std::endl;
    errno = error;
    return true;
}
}

extern "C" int __real_epoll_wait(int, epoll_event*, int, int);
extern "C" int __wrap_epoll_wait(int fd, epoll_event* events, int count, int timeout) {
    ++waits;
    return __real_epoll_wait(fd, events, count, timeout);
}

extern "C" int __real_accept4(int, sockaddr*, socklen_t*, int);
extern "C" int __wrap_accept4(int fd, sockaddr* address, socklen_t* length, int flags) {
    // ET 读尽队列时还会调用一次 accept4。只在有真实连接等待时消费测试步骤。
    listener_fd = fd;
    static std::ifstream steps("accept.steps");
    pollfd listener{fd, POLLIN, 0};
    if (poll(&listener, 1, 0) > 0 && (listener.revents & POLLIN) && inject_error(steps))
        return -1;
    return __real_accept4(fd, address, length, flags);
}

extern "C" int __real_epoll_ctl(int, int, int, epoll_event*);
extern "C" int __wrap_epoll_ctl(int epfd, int op, int fd, epoll_event* event) {
    if (op == EPOLL_CTL_ADD && fd == listener_fd) {
        static std::ifstream steps("rearm.steps");
        if (inject_error(steps))
            return -1;
    }
    return __real_epoll_ctl(epfd, op, fd, event);
}
