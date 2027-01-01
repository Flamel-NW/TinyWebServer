#ifndef REQUEST_TASK_H
#define REQUEST_TASK_H

#include <atomic>
#include <chrono>
#include <optional>

// 每个连接最多有一个在途任务。事件循环负责入队、取消和完成，只有工作线程尝试领取。
class RequestTask {
public:
    using Time = std::chrono::steady_clock::time_point;

    void enqueue(Time deadline) {
        queue_deadline_ = deadline;
        state_ = State::Queued;
    }

    bool try_start(Time now) {
        // 即使 epoll 尚未处理到期事件，也不能开始已过期的任务。
        if (now >= queue_deadline_)
            return false;
        started_ = now;
        auto expected = State::Queued;
        return state_.compare_exchange_strong(expected, State::Running);
    }

    // 到达排队期限时，取消与领取只能有一方成功。仅在观察到 Running 后读取开始时间。
    std::optional<Time> cancel_or_get_start() {
        auto expected = State::Queued;
        if (!state_.compare_exchange_strong(expected, State::Cancelled) && expected == State::Running)
            return started_;
        return std::nullopt;
    }

    // 已取消的任务仍需投递完成通知，之后事件循环才能释放连接。
    bool pending() const { return state_ != State::Idle; }
    void finish() { state_ = State::Idle; }

private:
    enum class State { Idle, Queued, Running, Cancelled };
    std::atomic<State> state_{State::Idle};
    Time queue_deadline_;
    Time started_;
};

#endif
