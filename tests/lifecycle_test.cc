#include "blocking_queue.h"
#include "request_task.h"
#include "thread_pool.h"
#include "timer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <future>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace {
void check(bool ok) {
    if (!ok)
        throw std::runtime_error("lifecycle check failed");
}

void test_timers() {
    using namespace std::chrono;
    const auto now = TimerUtil::Clock::now();
    TimerList timers;
    TimerUtil first, second, third;
    first.expire = second.expire = now + seconds(1);
    third.expire = now + seconds(2);
    timers.add_timer(&first);
    timers.add_timer(&second);
    timers.add_timer(&third);
    check(timers.wait_ms(now) == 1000);
    check(timers.wait_ms(first.expire - microseconds(50)) == 1);
    check(timers.wait_ms(first.expire) == 0);

    // 等时续期保持先后顺序。弹出后重新加入，再将最早的期限延后。
    timers.modify_timer(&first);
    check(timers.pop_expired(first.expire) == &first);
    timers.add_timer(&first);
    timers.add_timer(&first);
    second.expire = now + seconds(3);
    timers.modify_timer(&second);
    check(timers.wait_ms(now) == 1000);
    first.expire = now + seconds(3);
    timers.modify_timer(&first);
    check(timers.wait_ms(now) == 2000);
    second.expire = now + seconds(1);
    timers.modify_timer(&second);
    timers.del_timer(&first);
    timers.del_timer(&first);
    timers.modify_timer(&first);
    check(timers.pop_expired(now) == nullptr);
    check(timers.pop_expired(now + seconds(1)) == &second);
    check(timers.pop_expired(now + seconds(2)) == &third);
    check(timers.wait_ms(now) == -1 && timers.pop_expired(now + seconds(5)) == nullptr);

    first.expire = now + hours(24 * 30);
    timers.add_timer(&first);
    check(timers.wait_ms(now) == INT_MAX);
    TimerUtil listener{0, now + milliseconds(10)};
    timers.add_timer(&listener);
    check(timers.pop_expired(listener.expire) == &listener);
    timers.add_timer(&second);
    check(timers.pop_expired(second.expire) == &second);
    timers.del_timer(&first);
    check(timers.wait_ms(now) == -1);
}

void test_timer_ownership() {
    using namespace std::chrono;
    const TimerUtil::Clock::time_point now{};
    TimerUtil node{1, now + seconds(1)};
    {
        TimerList first;
        first.add_timer(&node);
        check(first.wait_ms(now) == 1000);
    }
    TimerList timers;
    timers.add_timer(&node);
    check(timers.wait_ms(now) == 1000);

    // 已挂入节点的副本可以单独入堆，两个等时节点按顺序弹出。
    TimerUtil copy = node;
    check(copy.id == node.id && copy.expire == node.expire);
    timers.add_timer(&copy);
    check(timers.pop_expired(node.expire) == &node);
    check(timers.pop_expired(node.expire) == &copy);
    check(timers.wait_ms(now) == -1);

    TimerList other;
    TimerUtil later{2, now + seconds(2)};
    timers.add_timer(&later);
    timers.add_timer(&node);
    other.add_timer(&node);
    timers.del_timer(&node);
    check(timers.wait_ms(now) == 2000 && other.wait_ms(now) == 1000);
    {
        TimerUtil local{3, now + seconds(3)};
        timers.add_timer(&local);
        local = node;
        check(local.id == node.id && timers.wait_ms(now) == 1000);
        check(other.pop_expired(node.expire) == &node);
        check(other.wait_ms(now) == -1);
    }
    // 堆顶先析构，剩余节点的下标和期限均应有效。
    check(timers.wait_ms(now) == 2000);
    timers.del_timer(&later);
    check(timers.wait_ms(now) == -1);
}

void test_timer_ordering() {
    using namespace std::chrono;
    using Time = TimerUtil::Clock::time_point;
    // 以独立的有序集合核对堆，使用窄时间窗口反复制造相同截止时间。
    std::vector<TimerUtil> nodes(257);
    std::vector<uint64_t> order(nodes.size());
    std::set<std::tuple<Time, uint64_t, size_t>> expected;
    uint64_t sequence = 0;
    std::mt19937 rng(42);
    TimerList timers;
    Time now{};
    auto expire = [&] {
        while (!expected.empty() && std::get<0>(*expected.begin()) <= now) {
            const auto i = std::get<2>(*expected.begin());
            check(timers.pop_expired(now) == &nodes[i]);
            order[i] = 0;
            expected.erase(expected.begin());
        }
        check(!timers.pop_expired(now));
        check(timers.wait_ms(now) == (expected.empty() ? -1 :
            duration_cast<milliseconds>(std::get<0>(*expected.begin()) - now).count()));
    };
    for (int step = 0; step < 20000; ++step) {
        const auto i = rng() % nodes.size();
        auto& node = nodes[i];
        if (order[i])
            check(expected.erase({node.expire, order[i], i}) == 1);
        if (rng() % 4 == 0) {
            timers.del_timer(&node);
            order[i] = 0;
        } else {
            node.expire = now + milliseconds(rng() % 32);
            if (order[i]) {
                timers.modify_timer(&node);
            } else {
                timers.add_timer(&node);
                order[i] = ++sequence;
            }
            expected.emplace(node.expire, order[i], i);
        }
        if (step % 12 == 0)
            now += milliseconds(1);
        expire();
    }
    now += milliseconds(32);
    expire();
    check(expected.empty());
}

void test_pool() {
    // 工作者停在屏障处，精确覆盖队列刚满、拒绝、恢复、排空。
    std::promise<void> started, release, drained;
    auto gate = release.get_future();
    std::atomic<int> finished{0};
    ThreadPool pool(1, 1);
    check(pool.append([&] {
        started.set_value();
        gate.wait();
        ++finished;
    }));
    started.get_future().wait();
    bool queued = pool.append([&] {
        ++finished;
        drained.set_value();
    });
    bool overflow = pool.append([] {});
    release.set_value();
    check(queued && !overflow);
    drained.get_future().wait();
    check(pool.append([&] { ++finished; }));
    pool.shutdown();
    check(finished == 3 && !pool.append([] {}));
    pool.shutdown();
    ThreadPool idle(3);
}

void test_pool_cancel() {
    // 超过排空期限时只取消排队任务，当前任务退出前仍保留其依赖。
    std::promise<void> running, finish;
    std::atomic<int> finished{0};
    ThreadPool cancelling(1);
    check(cancelling.append([&] {
        running.set_value();
        finish.get_future().wait();
        ++finished;
    }));
    running.get_future().wait();
    check(cancelling.append([&] { ++finished; }));
    cancelling.cancel_pending();
    finish.set_value();
    cancelling.shutdown();
    check(finished == 1 && !cancelling.append([] {}));
}

void test_request_task() {
    using namespace std::chrono;
    RequestTask task;
    const auto start = steady_clock::now();
    const auto deadline = start + seconds(15);
    check(!task.pending());
    task.enqueue(deadline);
    check(!task.try_start(deadline) && task.pending()); // 定时器尚未执行，领取时已到期
    task.finish();

    task.enqueue(deadline);
    check(!task.cancel_or_get_start() && !task.try_start(start) && task.pending());
    task.finish();

    const auto claimed = deadline - milliseconds(1);
    task.enqueue(deadline);
    check(task.try_start(claimed) && task.cancel_or_get_start() == claimed);
    task.finish();

    // 模拟工作线程取到时间戳后与事件循环同时尝试转换状态。
    for (int i = 0; i < 32; ++i) {
        task.enqueue(deadline);
        auto worker = std::async(std::launch::async, [&] { return task.try_start(claimed); });
        auto running = task.cancel_or_get_start();
        check(worker.get() == running.has_value());
        check(!running || *running == claimed);
        task.finish();
    }
    check(!task.pending());
}

void test_queue_shutdown() {
    BlockingQueue<int> queue(2);
    check(queue.push(1) && queue.push(2));
    queue.close();
    int value;
    check(!queue.push(3));
    check(queue.pop(value) && value == 1);
    check(queue.pop(value) && value == 2);
    check(!queue.pop(value));

    BlockingQueue<int> idle(1);
    auto reader = std::async(std::launch::async, [&] { return idle.pop(value); });
    idle.close();
    check(!reader.get());

    using namespace std::chrono_literals;
    BlockingQueue<int> full(1);
    check(full.push(1));
    auto writer = std::async(std::launch::async, [&] { return full.wait_push(2); });
    check(writer.wait_for(30ms) == std::future_status::timeout);
    full.close();
    check(!writer.get() && full.pop(value) && value == 1 && !full.pop(value, 5000));
}

void test_queue_fifo() {
    using namespace std::chrono;
    BlockingQueue<int> queue(2);
    int value = 0;
    check(!queue.front(value) && !queue.back(value) && !queue.pop(value, 0));
    check(queue.push(32) && queue.push(42) && queue.full() && !queue.push(52));
    check(queue.front(value) && value == 32 && queue.back(value) && value == 42);
    check(queue.pop(value) && value == 32 && queue.front(value) && value == 42);
    for (int n = 43; n < 1043; ++n) {
        check(queue.push(n) && queue.front(value) && value == n - 1);
        check(queue.back(value) && value == n && queue.pop(value, 0) && value == n - 1);
    }
    queue.clear();
    check(queue.empty() && queue.get_max_size() == 2);
    const auto start = steady_clock::now();
    check(!queue.pop(value, 120));
    const auto elapsed = steady_clock::now() - start;
    check(elapsed >= 110ms && elapsed < 2s);
    auto reader = std::async(std::launch::async, [&] { return queue.pop(value, 2000); });
    check(reader.wait_for(20ms) == std::future_status::timeout);
    check(queue.push(10) && reader.get() && value == 10);
}

void test_queue_concurrent() {
    using namespace std;
    BlockingQueue<int> queue(3);
    vector<future<vector<int>>> readers;
    vector<future<void>> writers;
    for (int i = 0; i < 4; ++i) {
        readers.push_back(async(launch::async, [&] {
            vector<int> items;
            int value;
            while (queue.pop(value))
                items.push_back(value);
            return items;
        }));
        writers.push_back(async(launch::async, [&, i] {
            for (int n = 0; n < 1000; ++n)
                check(queue.wait_push(1000 * i + n));
        }));
    }
    for (auto& writer : writers)
        writer.get();
    queue.close();
    vector<int> items;
    for (auto& reader : readers) {
        auto batch = reader.get();
        items.insert(items.end(), batch.begin(), batch.end());
    }
    sort(items.begin(), items.end());
    check(items.size() == 4000);
    for (int i = 0; i < 4000; ++i)
        check(items[i] == i);
}
}

int main(int argc, char** argv) {
    if (argc == 2 && std::string(argv[1]) == "timer")
        test_timers();
    else if (argc == 2 && std::string(argv[1]) == "timer_ownership")
        test_timer_ownership();
    else if (argc == 2 && std::string(argv[1]) == "timer_ordering")
        test_timer_ordering();
    else if (argc == 2 && std::string(argv[1]) == "pool")
        test_pool();
    else if (argc == 2 && std::string(argv[1]) == "cancel")
        test_pool_cancel();
    else if (argc == 2 && std::string(argv[1]) == "task")
        test_request_task();
    else if (argc == 2 && std::string(argv[1]) == "queue")
        test_queue_shutdown();
    else if (argc == 2 && std::string(argv[1]) == "fifo")
        test_queue_fifo();
    else if (argc == 2 && std::string(argv[1]) == "concurrent")
        test_queue_concurrent();
    else
        return 1;
}
