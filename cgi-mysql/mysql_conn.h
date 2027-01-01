#ifndef MYSQL_CONN_H
#define MYSQL_CONN_H

#include <mysql/mysql.h>

#include <chrono>
#include <memory>

class ConnPool {
    struct State;
    struct Return {
        std::shared_ptr<State> state;
        void operator()(MYSQL* conn) const;
    };

public:
    using Lease = std::unique_ptr<MYSQL, Return>;

    explicit ConnPool(int capacity);
    ~ConnPool();
    ConnPool(const ConnPool&) = delete;
    ConnPool& operator=(const ConnPool&) = delete;

    // 超时、停机或重连失败均返回空租约。租约可在池关闭后安全释放。
    Lease acquire(std::chrono::milliseconds timeout = std::chrono::seconds(1));
    bool stopped() const;
    void shutdown();

private:
    std::shared_ptr<State> state_;
};

#endif
