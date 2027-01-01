#ifndef MYSQL_CONN_H
#define MYSQL_CONN_H

#include <mysql.h>

#include <chrono>
#include <memory>

// 离线工具独占连接，释放时直接关闭，迁移会话设置不会进入服务连接池。
using MysqlConnection = std::unique_ptr<MYSQL, decltype(&mysql_close)>;
MysqlConnection open_migration_connection();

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

    // 优先使用健康的空闲连接。等待超时、停机或无可用连接时返回空租约。
    // 超时限制池内等待，正在进行的 MySQL 调用受客户端超时控制。
    Lease acquire(std::chrono::milliseconds timeout = std::chrono::seconds(1));
    bool stopped() const;
    void shutdown();

private:
    std::shared_ptr<State> state_;
};

#endif
