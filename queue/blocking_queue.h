#ifndef BLOCKING_QUEUE_H
#define BLOCKING_QUEUE_H

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

// 有界 FIFO。head_ 始终指向下一次出队的位置，尾部由 head_ 和 size_ 推导。
template <typename T>
class BlockingQueue {
public:
    explicit BlockingQueue(int capacity = 1000) {
        if (capacity <= 0)
            throw std::invalid_argument("Queue capacity must be positive");
        slots_.resize(capacity);
    }

    BlockingQueue(const BlockingQueue&) = delete;
    BlockingQueue& operator=(const BlockingQueue&) = delete;

    // 关闭后拒绝新元素，已有元素仍可取完。所有者应先关闭并回收使用者，再销毁队列。
    void close() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            closed_ = true;
        }
        readable_.notify_all();
        writable_.notify_all();
    }

    void clear() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            while (size_)
                remove_front();
        }
        writable_.notify_all();
    }

    bool full() const { return get_size() == get_max_size(); }
    bool empty() const { return get_size() == 0; }
    int get_max_size() const { return static_cast<int>(slots_.size()); }

    int get_size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return static_cast<int>(size_);
    }

    std::size_t full_waits() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return full_waits_;
    }

    bool front(T& value) const {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!size_)
            return false;
        value = *slots_[head_];
        return true;
    }

    bool back(T& value) const {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!size_)
            return false;
        value = *slots_[(head_ + size_ - 1) % slots_.size()];
        return true;
    }

    // push 在满队列上立即失败。wait_push 等待空位或关闭。
    bool push(T item) { return enqueue(std::move(item), false); }
    bool wait_push(T item) { return enqueue(std::move(item), true); }

    bool pop(T& item) {
        std::unique_lock<std::mutex> lock(mutex_);
        readable_.wait(lock, [this] { return closed_ || size_; });
        return take(item, lock);
    }

    // 使用同一个单调时钟截止时间，非正毫秒数只尝试一次。
    bool pop(T& item, int timeout_ms) {
        using namespace std::chrono;
        const auto deadline = steady_clock::now() + milliseconds(timeout_ms);
        std::unique_lock<std::mutex> lock(mutex_);
        if (timeout_ms > 0)
            readable_.wait_until(lock, deadline, [this] { return closed_ || size_; });
        return take(item, lock);
    }

private:
    bool enqueue(T&& item, bool wait) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!closed_ && size_ == slots_.size()) {
            if (!wait)
                return false;
            ++full_waits_;
            writable_.wait(lock, [this] { return closed_ || size_ < slots_.size(); });
        }
        if (closed_)
            return false;
        slots_[(head_ + size_) % slots_.size()].emplace(std::move(item));
        ++size_;
        lock.unlock();
        readable_.notify_one();
        return true;
    }

    void remove_front() {
        slots_[head_].reset();
        head_ = (head_ + 1) % slots_.size();
        --size_;
    }

    bool take(T& item, std::unique_lock<std::mutex>& lock) {
        if (!size_)
            return false;
        item = std::move(*slots_[head_]);
        remove_front();
        lock.unlock();
        writable_.notify_one();
        return true;
    }

    mutable std::mutex mutex_;
    std::condition_variable readable_;
    std::condition_variable writable_;
    std::vector<std::optional<T>> slots_;
    std::size_t head_ = 0;
    std::size_t size_ = 0;
    std::size_t full_waits_ = 0;
    bool closed_ = false;
};

#endif
