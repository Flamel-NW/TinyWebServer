#include "user_store.h"

#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>

using namespace std;
using namespace chrono_literals;

static_assert(!is_copy_constructible_v<ConnPool>);
static_assert(!is_copy_constructible_v<ConnPool::Lease>);

void test_partial_failure(bool expired_last) {
    ConnPool pool(2);
    auto live = pool.acquire();
    auto expired = pool.acquire();
    if (!live || !expired || mysql_query(expired.get(), "SET SESSION wait_timeout=1"))
        throw runtime_error("cannot prepare expiring session");
    this_thread::sleep_for(1700ms);
    if (mysql_ping(live.get()) || !mysql_ping(expired.get()))
        throw runtime_error("unexpected test session state");
    auto id = mysql_thread_id(live.get());

    // 仅在单线程阶段改变本测试进程的新建连接路径，不影响已建立的会话。
    const char* socket = getenv("MYSQL_UNIX_PORT");
    if (!socket || !*socket)
        throw runtime_error("temporary test socket required");
    string path(socket);
    if (setenv("MYSQL_UNIX_PORT", (path + ".offline").c_str(), 1))
        throw runtime_error("cannot simulate connection outage");
    if (expired_last) {
        live.reset();
        expired.reset();
    } else {
        expired.reset();
        live.reset();
    }
    for (int i = 0; i < 5; ++i) {
        auto lease = pool.acquire();
        if (!lease || mysql_thread_id(lease.get()) != id)
            throw runtime_error("healthy session skipped during partial failure");
    }
    auto held = pool.acquire();
    if (!held || pool.acquire(200ms))
        throw runtime_error("broken slot unexpectedly available");
    // 失效槽重建失败后，健康连接归还仍应立即唤醒等待者。
    auto waiting = async(launch::async, [&] { return pool.acquire(1s); });
    held.reset();
    auto reused = waiting.get();
    if (!reused || mysql_thread_id(reused.get()) != id)
        throw runtime_error("returned healthy connection was not reused");
    if (setenv("MYSQL_UNIX_PORT", path.c_str(), 1))
        throw runtime_error("cannot restore test socket");
    auto repaired = pool.acquire();
    if (!repaired || mysql_ping(repaired.get()) || mysql_thread_id(repaired.get()) == id ||
        pool.acquire(10ms))
        throw runtime_error("pool capacity did not recover exactly");
}

int main() try {
    test_partial_failure(true);
    test_partial_failure(false);
    cout << "部分失效、两种归还顺序、健康连接复用和满容量恢复通过\n";
    ConnPool::Lease last;
    {
        ConnPool pool(1);
        UserStore users(pool);
        auto held = pool.acquire();
        if (!held)
            throw runtime_error("initial lease failed");

        const auto start = chrono::steady_clock::now();
        if (pool.acquire(100ms) || chrono::steady_clock::now() - start < 90ms)
            throw runtime_error("exhausted pool did not wait for timeout");

        if (users.login("pool-test", "unused") != UserStore::Result::Unavailable)
            throw runtime_error("pool exhaustion must not look like invalid credentials");

        auto waiting = async(launch::async, [&] {
            auto db = pool.acquire(2s);
            return db && mysql_ping(db.get()) == 0;
        });
        if (waiting.wait_for(50ms) != future_status::timeout)
            throw runtime_error("second borrower received a busy connection");
        held.reset();
        if (!waiting.get())
            throw runtime_error("returned connection not usable");

        last = pool.acquire();
        auto stopped = async(launch::async, [&] { return !pool.acquire(5s); });
        if (!last || stopped.wait_for(50ms) != future_status::timeout)
            throw runtime_error("connection not returned at scope exit");
        pool.shutdown();
        if (stopped.wait_for(1s) != future_status::ready || !stopped.get() || pool.acquire())
            throw runtime_error("shutdown did not wake or reject borrowers");
    }
    if (mysql_ping(last.get()))
        throw runtime_error("outstanding lease invalidated");
    last.reset();
    cout << "连接池等待、超时、归还、停机唤醒和在途租约通过\n";
    return 0;
} catch (const exception& error) {
    cerr << error.what() << '\n';
    return 1;
}
