#include "utils.h"

#include <sys/epoll.h>
#include <sys/socket.h>

namespace {
bool register_event(int epollfd, int op, int fd, uint64_t id, uint32_t events) {
    epoll_event event{};
    event.data.u64 = id;
    event.events = events;
    return epoll_ctl(epollfd, op, fd, &event) == 0;
}
}

bool Utils::add_fd(int epollfd, int fd, uint64_t id, uint32_t events) {
    return register_event(epollfd, EPOLL_CTL_ADD, fd, id, events);
}

bool Utils::modify_fd(int epollfd, int fd, uint64_t id, uint32_t events) {
    return register_event(epollfd, EPOLL_CTL_MOD, fd, id, events);
}

void Utils::send_busy(int fd) {
    static constexpr char busy[] = "HTTP/1.1 503 Service Unavailable\r\n"
                                   "Content-Length: 0\r\nConnection: close\r\n\r\n";
    send(fd, busy, sizeof(busy) - 1, MSG_DONTWAIT | MSG_NOSIGNAL);
}
