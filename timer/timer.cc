#include "timer.h"

#include <climits>

TimerUtil& TimerUtil::operator=(const TimerUtil& other) {
    id = other.id;
    expire = other.expire;
    if (owner_)
        owner_->modify_timer(this);
    return *this;
}

TimerUtil::~TimerUtil() {
    if (owner_)
        owner_->del_timer(this);
}

TimerList::~TimerList() {
    // 先析构的节点已自行摘除，剩余节点可继续用于其他堆。
    for (auto* timer : heap_)
        timer->owner_ = nullptr;
}

bool TimerList::earlier(const TimerUtil* a, const TimerUtil* b) {
    // 同一截止时间按入堆顺序处理，原地续期不改变该顺序。
    return a->expire < b->expire || (a->expire == b->expire && a->order_ < b->order_);
}

void TimerList::place(std::size_t index, TimerUtil* timer) {
    heap_[index] = timer;
    timer->index_ = index;
}

// 直接从节点所在位置调整，提前和延后都只经过一条堆路径。
void TimerList::adjust(std::size_t index) {
    auto* timer = heap_[index];
    const auto start = index;
    while (index > 0) {
        const auto parent = (index - 1) / 2;
        if (!earlier(timer, heap_[parent]))
            break;
        place(index, heap_[parent]);
        index = parent;
    }
    if (index == start) {
        while (index < heap_.size() / 2) {
            auto child = index * 2 + 1;
            if (child + 1 < heap_.size() && earlier(heap_[child + 1], heap_[child]))
                ++child;
            if (!earlier(heap_[child], timer))
                break;
            place(index, heap_[child]);
            index = child;
        }
    }
    place(index, timer);
}

void TimerList::add_timer(TimerUtil* timer) {
    if (timer->owner_ == this) {
        modify_timer(timer);
        return;
    }
    // 先扩容，分配失败时节点仍留在原堆。
    heap_.push_back(timer);
    if (timer->owner_)
        timer->owner_->del_timer(timer);
    timer->owner_ = this;
    timer->order_ = next_order_++;
    adjust(heap_.size() - 1);
}

void TimerList::del_timer(TimerUtil* timer) {
    if (timer->owner_ != this)
        return;
    const auto index = timer->index_;
    timer->owner_ = nullptr;
    heap_[index] = heap_.back();
    heap_.pop_back();
    if (index < heap_.size())
        adjust(index);
}

void TimerList::modify_timer(TimerUtil* timer) {
    if (timer->owner_ == this)
        adjust(timer->index_);
}

int TimerList::wait_ms(TimerUtil::Clock::time_point now) const {
    if (heap_.empty())
        return -1;
    if (heap_.front()->expire <= now)
        return 0;
    const auto delay = heap_.front()->expire - now;
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(delay);
    if (ms < delay)
        ms += std::chrono::milliseconds(1);
    return ms.count() >= INT_MAX ? INT_MAX : static_cast<int>(ms.count());
}

TimerUtil* TimerList::pop_expired(TimerUtil::Clock::time_point now) {
    if (heap_.empty() || heap_.front()->expire > now)
        return nullptr;
    TimerUtil* timer = heap_.front();
    del_timer(timer);
    return timer;
}
