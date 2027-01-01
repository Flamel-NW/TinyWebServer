#ifndef THREAD_POOL_H
#define THREAD_POOL_H

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

// 队列有界。关闭时拒绝新任务，排空已接受的任务后回收所有线程。
class ThreadPool {
public:
    using Job = std::function<void()>;
    static constexpr size_t default_capacity = 10000;

    explicit ThreadPool(int thread_count, size_t max_requests = default_capacity)
        : max_requests_(max_requests) {
        if (thread_count <= 0 || max_requests == 0)
            throw std::invalid_argument("invalid thread pool size");
        threads_.reserve(thread_count);
        try {
            for (int i = 0; i < thread_count; ++i)
                threads_.emplace_back(&ThreadPool::run, this);
        } catch (...) {
            shutdown();
            throw;
        }
    }

    ~ThreadPool() { shutdown(); }

    bool append(Job job) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_ || workqueue_.size() >= max_requests_)
                return false;
            workqueue_.push_back(std::move(job));
        }
        ready_.notify_one();
        return true;
    }

    // 排空超时后取消尚未开始的任务。正在执行的任务仍须通过 shutdown 等待。
    void cancel_pending() {
        std::deque<Job> cancelled;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
            cancelled.swap(workqueue_);
        }
        ready_.notify_all();
    }

    // 由线程池的所有者调用，返回后才可以释放任务引用的资源。
    void shutdown() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        ready_.notify_all();
        for (auto& thread : threads_)
            thread.join();
        threads_.clear();
    }

private:
    void run() {
        for (;;) {
            Job job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                ready_.wait(lock, [this] { return stopping_ || !workqueue_.empty(); });
                if (workqueue_.empty())
                    return;
                job = std::move(workqueue_.front());
                workqueue_.pop_front();
            }
            job();
        }
    }

    const size_t max_requests_;
    std::vector<std::thread> threads_;
    std::deque<Job> workqueue_;
    std::mutex mutex_;
    std::condition_variable ready_;
    bool stopping_ = false;
};

#endif
