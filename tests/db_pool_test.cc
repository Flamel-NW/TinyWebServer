#include "user_store.h"

#include <chrono>
#include <future>
#include <iostream>
#include <stdexcept>
#include <type_traits>

using namespace std;
using namespace chrono_literals;

static_assert(!is_copy_constructible_v<ConnPool>);
static_assert(!is_copy_constructible_v<ConnPool::Lease>);

int main() try {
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
