#ifndef TIMER_H
#define TIMER_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

class TimerList;

// 由事件循环单线程管理。节点挂入期间地址保持不变，节点和堆均可先析构。
struct TimerUtil {
    using Clock = std::chrono::steady_clock;

    TimerUtil() = default;
    TimerUtil(uint64_t id, Clock::time_point expire) : id(id), expire(expire) {}
    // 只复制业务字段，赋值时保留目标节点原有的挂入关系。
    TimerUtil(const TimerUtil& other) : TimerUtil(other.id, other.expire) {}
    TimerUtil& operator=(const TimerUtil& other);
    ~TimerUtil();

    uint64_t id = 0;
    Clock::time_point expire;

private:
    friend class TimerList;
    TimerList* owner_ = nullptr;
    std::size_t index_ = 0; // 仅在 owner_ 非空时有效
    uint64_t order_ = 0;
};

class TimerList {
public:
    TimerList() = default;
    ~TimerList();
    TimerList(const TimerList&) = delete;
    TimerList& operator=(const TimerList&) = delete;

    // 重复挂入同一堆时调整期限，挂入其他堆时从原堆转移。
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
