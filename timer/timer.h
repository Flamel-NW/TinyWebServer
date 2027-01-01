#ifndef TIMER_H
#define TIMER_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

// 节点由连接或监听器持有，挂入定时器期间地址保持不变。
struct TimerUtil {
    using Clock = std::chrono::steady_clock;

    TimerUtil() = default;
    TimerUtil(uint64_t id, Clock::time_point expire) : id(id), expire(expire) {}
    uint64_t id = 0;
    Clock::time_point expire;

private:
    friend class TimerList;
    static constexpr auto detached = std::numeric_limits<std::size_t>::max();
    std::size_t index_ = detached;
    uint64_t order_ = 0;
};

class TimerList {
public:
    TimerList() = default;
    TimerList(const TimerList&) = delete;
    TimerList& operator=(const TimerList&) = delete;

    void add_timer(TimerUtil* timer);
    void modify_timer(TimerUtil* timer);
    void del_timer(TimerUtil* timer);

    // epoll_wait 的最长等待时间，没有定时器时返回 -1。
    int wait_ms(TimerUtil::Clock::time_point now) const;
    TimerUtil* pop_expired(TimerUtil::Clock::time_point now);

private:
    static bool earlier(const TimerUtil* a, const TimerUtil* b);
    void place(std::size_t index, TimerUtil* timer);
    void adjust(std::size_t index);

    std::vector<TimerUtil*> heap_;
    uint64_t next_order_ = 0;
};

#endif
