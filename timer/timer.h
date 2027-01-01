#ifndef TIMER_H
#define TIMER_H

#include <chrono>
#include <cstdint>

// 节点由连接持有，链表只维护顺序。单调时钟不受系统时间校准影响。
struct TimerUtil {
    using Clock = std::chrono::steady_clock;

    uint64_t id = 0;
    Clock::time_point expire;
    TimerUtil* pre = nullptr;
    TimerUtil* next = nullptr;
};

class TimerList {
public:
    void add_timer(TimerUtil* timer);
    void modify_timer(TimerUtil* timer);
    void del_timer(TimerUtil* timer);

    // epoll_wait 的最长等待时间，空链表返回 -1。
    int wait_ms(TimerUtil::Clock::time_point now) const;
    TimerUtil* pop_expired(TimerUtil::Clock::time_point now);

private:
    TimerUtil* head_ = nullptr;
    TimerUtil* tail_ = nullptr;
};

#endif
