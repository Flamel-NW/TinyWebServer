#include "mysql_conn.h"

#include <sodium.h>

#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

using namespace std;

namespace {
using Handle = MysqlConnection;

// 只在建连时读取口令，连接池和 HTTP 对象均不保存配置副本。
struct DbPassword {
    char data[4096]{};
    ~DbPassword() { sodium_memzero(data, sizeof(data)); }

    const char* read() {
        const char* file = getenv("TWS_DB_PASSWORD_FILE");
        const char* value = getenv("TWS_DB_PASSWORD");
        if (file && value)
            throw runtime_error("Specify only one of TWS_DB_PASSWORD_FILE and TWS_DB_PASSWORD");
        if (file) {
            ifstream input(file, ios::binary);
            input.read(data, sizeof(data));
            if (!input.eof() || input.bad())
                throw runtime_error("Cannot read TWS_DB_PASSWORD_FILE or file too large");
            size_t length = input.gcount();
            if (length && data[length - 1] == '\n')
                data[--length] = '\0';
            if (length && data[length - 1] == '\r')
                data[--length] = '\0';
            if (memchr(data, '\0', length) || strpbrk(data, "\r\n"))
                throw runtime_error("Expected a single line in TWS_DB_PASSWORD_FILE");
            value = data;
        }
        if (!value || !*value)
            throw runtime_error("Set TWS_DB_PASSWORD_FILE or TWS_DB_PASSWORD");
        return value;
    }
};

Handle connect_db() {
    const char* user = getenv("TWS_DB_USER");
    const char* database = getenv("TWS_DB_NAME");
    if (!user || !*user)
        throw runtime_error("Set TWS_DB_USER");
    if (!database || !*database)
        database = "tiny_web_server";

    Handle conn(mysql_init(nullptr), mysql_close);
    unsigned int seconds = 3;
    if (!conn || mysql_options(conn.get(), MYSQL_OPT_CONNECT_TIMEOUT, &seconds) ||
        mysql_options(conn.get(), MYSQL_OPT_READ_TIMEOUT, &seconds) ||
        mysql_options(conn.get(), MYSQL_OPT_WRITE_TIMEOUT, &seconds) ||
        mysql_options(conn.get(), MYSQL_SET_CHARSET_NAME, "utf8mb4"))
        throw runtime_error("Cannot initialize MySQL client");

    DbPassword password;
    if (!mysql_real_connect(conn.get(), "localhost", user, password.read(), database,
                            3306, getenv("MYSQL_UNIX_PORT"), 0))
        throw runtime_error("MySQL connection failed (error " + to_string(mysql_errno(conn.get())) + ")");
    if (mysql_autocommit(conn.get(), true))
        throw runtime_error("Cannot enable MySQL autocommit");
    return conn;
}

struct ThreadContext {
    bool ready = mysql_thread_init() == 0;
    ~ThreadContext() { if (ready) mysql_thread_end(); }
};
}

MysqlConnection open_migration_connection() {
    auto conn = connect_db();
    // 预检时写连接空闲，结果集发送完后读连接可能在等待逐行哈希。
    if (mysql_query(conn.get(), "SET SESSION wait_timeout = "
                                "CAST(GREATEST(@@SESSION.wait_timeout, 28800) AS UNSIGNED)"))
        throw runtime_error("Cannot configure migration session timeout");
    return conn;
}

struct ConnPool::State {
    explicit State(int capacity) : capacity(capacity) {}

    mutex lock;
    condition_variable available;
    const size_t capacity;
    vector<Handle> idle;
    // 失效句柄立即释放，只保留待重建的槽位计数。每次只允许一个借用者重连。
    size_t missing = 0;
    bool reconnecting = false;
    chrono::steady_clock::time_point retry_at{};
    bool stopping = false;

    // 持锁预留重连机会，执行阻塞操作时让其他借用者继续使用已归还的连接。
    Handle repair(unique_lock<mutex>& guard) {
        reconnecting = true;
        guard.unlock();
        Handle replacement(nullptr, mysql_close);
        try {
            replacement = connect_db();
        } catch (const runtime_error&) {
            // 失败时保留缺口，并在整个池中限制重试频率。
        }
        guard.lock();
        reconnecting = false;
        if (replacement)
            --missing;
        else
            retry_at = chrono::steady_clock::now() + chrono::milliseconds(100);
        available.notify_all();
        return replacement;
    }
};

ConnPool::ConnPool(int capacity) {
    if (capacity <= 0)
        throw invalid_argument("Invalid MySQL pool size");
    state_ = make_shared<State>(capacity);
    state_->idle.reserve(capacity);
    for (int i = 0; i < capacity; ++i)
        state_->idle.push_back(connect_db());
}

ConnPool::~ConnPool() {
    shutdown();
}

bool ConnPool::stopped() const {
    lock_guard<mutex> guard(state_->lock);
    return state_->stopping;
}

void ConnPool::shutdown() {
    vector<Handle> closing;
    {
        lock_guard<mutex> guard(state_->lock);
        state_->stopping = true;
        closing.swap(state_->idle);
    }
    state_->available.notify_all();
    // 关闭空闲连接时不持锁。在途连接由最后一个租约归还时关闭。
}

void ConnPool::Return::operator()(MYSQL* conn) const {
    Handle handle(conn, mysql_close);
    {
        lock_guard<mutex> guard(state->lock);
        if (state->stopping)
            return;
        state->idle.push_back(std::move(handle));
    }
    state->available.notify_one();
}

ConnPool::Lease ConnPool::acquire(chrono::milliseconds timeout) {
    thread_local ThreadContext context;
    if (!context.ready)
        return {};

    using Clock = chrono::steady_clock;
    const auto deadline = Clock::now() + timeout;
    auto state = state_;
    unique_lock<mutex> guard(state->lock);
    bool attempted = false;
    // 等待、探测和重建共享截止时间。一次借用至多探测一池连接、尝试一次新建。
    size_t probes = state->capacity;
    while (!state->stopping) {
        Handle candidate(nullptr, mysql_close);
        if (!state->idle.empty()) {
            if (!probes)
                return {};
            --probes;
            candidate = std::move(state->idle.back());
            state->idle.pop_back();
            guard.unlock();
            if (mysql_ping(candidate.get()) != 0) {
                candidate.reset();
                guard.lock();
                ++state->missing;
                state->available.notify_one();
                if (Clock::now() >= deadline)
                    return {};
                continue;
            }
            guard.lock();
        } else {
            const auto now = Clock::now();
            if (attempted || now >= deadline)
                return {};
            const bool can_repair = state->missing && !state->reconnecting;
            if (!can_repair || now < state->retry_at) {
                const auto wake = can_repair ? min(deadline, state->retry_at) : deadline;
                state->available.wait_until(guard, wake);
                continue;
            }
            // 仅在执行 SQL 前修复，结果未知的写入不做重放。
            attempted = true;
            candidate = state->repair(guard);
            if (!candidate)
                continue; // 重连期间可能有健康连接归还。
        }
        if (state->stopping) {
            guard.unlock();
            return {};
        }
        return Lease(candidate.release(), Return{state});
    }
    return {};
}
