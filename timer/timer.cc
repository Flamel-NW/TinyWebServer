#include "timer.h"

#include <climits>

void TimerList::add_timer(TimerUtil* timer) {
    // 新建和续期通常都在尾部，同一时刻到期的节点保持插入顺序。
    TimerUtil* prev = tail_;
    while (prev && prev->expire > timer->expire)
        prev = prev->pre;

    timer->pre = prev;
    timer->next = prev ? prev->next : head_;
    if (prev)
        prev->next = timer;
    else
        head_ = timer;
    if (timer->next)
        timer->next->pre = timer;
    else
        tail_ = timer;
}

void TimerList::del_timer(TimerUtil* timer) {
    if (timer->pre)
        timer->pre->next = timer->next;
    else if (timer == head_)
        head_ = timer->next;
    else
        return; // 已摘除

    if (timer->next)
        timer->next->pre = timer->pre;
    else
        tail_ = timer->pre;
    timer->pre = timer->next = nullptr;
}

void TimerList::modify_timer(TimerUtil* timer) {
    if ((!timer->next || timer->expire <= timer->next->expire) &&
        (!timer->pre || timer->pre->expire <= timer->expire))
        return;
    del_timer(timer);
    add_timer(timer);
}

int TimerList::wait_ms(TimerUtil::Clock::time_point now) const {
    if (!head_)
        return -1;
    if (head_->expire <= now)
        return 0;
    const auto delay = head_->expire - now;
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(delay);
    if (ms < delay)
        ms += std::chrono::milliseconds(1);
    return ms.count() >= INT_MAX ? INT_MAX : static_cast<int>(ms.count());
}

TimerUtil* TimerList::pop_expired(TimerUtil::Clock::time_point now) {
    if (!head_ || head_->expire > now)
        return nullptr;
    TimerUtil* timer = head_;
    del_timer(timer);
    return timer;
}
