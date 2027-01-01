#ifndef LISTENER_LOG_H
#define LISTENER_LOG_H

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

// 接入故障只占一个待上报位置。慢日志不能阻塞事件循环或占用请求工作线程。
class ListenerLog {
public:
    ListenerLog();
    ~ListenerLog();
    void record(int error, std::chrono::milliseconds delay);

private:
    struct Snapshot {
        uint64_t total = 0;
        int error = 0;
        std::chrono::milliseconds delay{};
        std::chrono::system_clock::time_point time{};
    };

    void run();

    std::mutex mutex_;
    std::condition_variable ready_;
    Snapshot latest_;
    bool stopping_ = false;
    std::thread worker_;
};

#endif
