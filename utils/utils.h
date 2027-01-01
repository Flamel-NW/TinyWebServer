#ifndef UTILS_H
#define UTILS_H

#include <cstdint>

namespace Utils {
    // data.u64 始终保存事件标识，客户端使用每次接入时分配的连接编号。
    bool add_fd(int epollfd, int fd, uint64_t id, uint32_t events);
    bool modify_fd(int epollfd, int fd, uint64_t id, uint32_t events);
    void send_busy(int fd);
}

#endif
