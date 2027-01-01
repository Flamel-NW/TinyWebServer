#include "mysql_conn.h"

#include <sodium.h>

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
using Handle = unique_ptr<MYSQL, decltype(&mysql_close)>;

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

struct ConnPool::State {
    mutex lock;
    condition_variable available;
    vector<Handle> idle;
    bool stopping = false;
};

ConnPool::ConnPool(int capacity) : state_(make_shared<State>()) {
    if (capacity <= 0)
        throw invalid_argument("Invalid MySQL pool size");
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

    auto state = state_;
    unique_lock<mutex> guard(state->lock);
    if (!state->available.wait_for(guard, timeout, [&] {
            return state->stopping || !state->idle.empty();
        }) || state->stopping)
        return {};

    Lease lease(state->idle.back().release(), Return{state});
    state->idle.pop_back();
    guard.unlock();

    // 只在执行 SQL 之前重连，不自动重放结果未知的写操作。
    if (mysql_ping(lease.get()) != 0) {
        try {
            auto replacement = connect_db();
            mysql_close(lease.release());
            lease.reset(replacement.release());
        } catch (const runtime_error&) {
            // 失效句柄归位，下一次借用可重试，不永久扣减容量。
            return {};
        }
    }
    return lease;
}
