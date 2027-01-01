#ifndef USER_STORE_H
#define USER_STORE_H

#include "mysql_conn.h"

#include <string_view>

class UserStore {
public:
    enum class Result { Success, Duplicate, Invalid, Unavailable, Error };
    enum class LegacySource { Form, Raw };

    explicit UserStore(ConnPool& pool);
    Result register_user(std::string_view name, std::string_view password);
    Result login(std::string_view name, std::string_view password);

    // 仅供离线迁移工具使用，旧表保持只读。
    static void migrate_legacy(LegacySource source);

private:
    ConnPool& pool_;
};

#endif
