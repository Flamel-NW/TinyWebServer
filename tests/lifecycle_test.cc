#include "blocking_queue.h"
#include "thread_pool.h"
#include "timer.h"

#include <atomic>
#include <chrono>
#include <future>
#include <stdexcept>
#include <string>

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

    // 等时续期，再把头节点移到尾部。
    timers.modify_timer(&first);
    check(first.pre == nullptr && first.next == &second);
    first.expire = now + seconds(3);
    timers.modify_timer(&first);
    check(second.pre == nullptr && second.next == &third);
    check(third.next == &first && first.pre == &third && first.next == nullptr);

    third.expire = now + seconds(4);
    timers.modify_timer(&third);
    check(first.next == &third && third.pre == &first);
    timers.del_timer(&first);
    check(second.next == &third && third.pre == &second);
    check(timers.pop_expired(now) == nullptr);
    check(timers.pop_expired(now + seconds(1)) == &second);
    check(timers.pop_expired(now + seconds(4)) == &third);
    check(timers.wait_ms(now) == -1 && timers.pop_expired(now + seconds(5)) == nullptr);

    timers.add_timer(&first);
    timers.del_timer(&first);
    timers.del_timer(&first);
    timers.add_timer(&second);
    check(timers.pop_expired(now + seconds(2)) == &second);
    check(timers.wait_ms(now) == -1);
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
}
}

int main(int argc, char** argv) {
    if (argc == 2 && std::string(argv[1]) == "timer")
        test_timers();
    else if (argc == 2 && std::string(argv[1]) == "pool")
        test_pool();
    else if (argc == 2 && std::string(argv[1]) == "queue")
        test_queue_shutdown();
    else
        return 1;
}
