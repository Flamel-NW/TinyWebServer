#include "user_store.h"
#include "url_codec.h"

#include <mysqld_error.h>
#include <sodium.h>

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <string>
#include <unordered_set>

using namespace std;

namespace {
using Result = UserStore::Result;
using Statement = unique_ptr<MYSQL_STMT, decltype(&mysql_stmt_close)>;
using Rows = unique_ptr<MYSQL_RES, decltype(&mysql_free_result)>;

void initialize_store(MYSQL* db) {
    if (sodium_init() < 0)
        throw runtime_error("Cannot initialize libsodium");
    if (mysql_query(db, "SELECT username, password_hash FROM `user` LIMIT 0"))
        throw runtime_error("Cannot read user table (username, password_hash). Check schema and grants.");
    Rows fields(mysql_store_result(db), mysql_free_result);
    if (!fields)
        throw runtime_error("Cannot read user table metadata");

    // 用户名按表单解码后的字节精确匹配。单列、非前缀的唯一索引负责并发去重。
    constexpr char schema[] = R"SQL(
        SELECT 1 FROM information_schema.tables t
        JOIN information_schema.columns u USING (table_schema, table_name)
        JOIN information_schema.columns h USING (table_schema, table_name)
        WHERE t.table_schema = DATABASE() AND t.table_name = 'user' AND t.engine = 'InnoDB'
          AND u.column_name = 'username' AND u.data_type = 'varbinary'
          AND u.character_maximum_length >= 100 AND u.is_nullable = 'NO'
          AND h.column_name = 'password_hash' AND h.data_type = 'varchar'
          AND h.character_maximum_length >= 128 AND h.is_nullable = 'NO'
          AND NOT EXISTS (SELECT 1 FROM information_schema.columns
                          WHERE table_schema = DATABASE() AND table_name = 'user' AND column_name = 'passwd')
          AND EXISTS (SELECT 1 FROM information_schema.statistics
                      WHERE table_schema = DATABASE() AND table_name = 'user' AND non_unique = 0
                      GROUP BY index_name HAVING COUNT(*) = 1 AND MAX(column_name) = 'username'
                      AND MAX(sub_part) IS NULL)
    )SQL";
    if (mysql_query(db, schema))
        throw runtime_error("Cannot check user table constraints");
    Rows rows(mysql_store_result(db), mysql_free_result);
    if (!rows || !mysql_num_rows(rows.get()))
        throw runtime_error("Incompatible user table. See cgi-mysql/schema.sql and migration instructions.");
}

MYSQL_BIND text_param(string_view text) {
    MYSQL_BIND param{};
    param.buffer_type = MYSQL_TYPE_STRING;
    param.buffer = const_cast<char*>(text.data());
    param.buffer_length = text.size();
    return param;
}

bool legacy_field(string_view input, UserStore::LegacySource source, string& value) {
    if (source == UserStore::LegacySource::Form)
        return url::decode_credential(input, value);
    if (input.empty() || input.size() > 100 ||
        any_of(input.begin(), input.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; }))
        return false;
    value.assign(input);
    return true;
}

struct LegacyPassword {
    char* raw;
    size_t size;
    string value;
    ~LegacyPassword() {
        if (raw)
            sodium_memzero(raw, size);
        sodium_memzero(value.data(), value.size());
    }
};

// 两次流式读取同一个只读快照。预检只保留用户名，不缓存整表明文密码。
template <typename Visit>
size_t read_legacy(MYSQL* db, UserStore::LegacySource source, Visit visit) {
    // raw 必须在服务端将两列标为二进制，避免按旧列声明转成连接字符集。
    const char* sql = source == UserStore::LegacySource::Raw
        ? "SELECT CAST(username AS BINARY), CAST(passwd AS BINARY) FROM user_legacy"
        : "SELECT username, passwd FROM user_legacy";
    if (mysql_query(db, sql))
        throw runtime_error("Cannot read user_legacy (username, passwd)");
    Rows rows(mysql_use_result(db), mysql_free_result);
    if (!rows)
        throw runtime_error("Cannot read user_legacy result");
    size_t count = 0;
    while (MYSQL_ROW row = mysql_fetch_row(rows.get())) {
        auto lengths = mysql_fetch_lengths(rows.get());
        if (!lengths)
            throw runtime_error("Cannot read legacy field lengths");
        LegacyPassword password{row[1], lengths[1], {}};
        string name;
        if (!row[0] || !row[1] || !legacy_field({row[0], lengths[0]}, source, name) ||
            !legacy_field({row[1], lengths[1]}, source, password.value))
            throw runtime_error("Legacy account has invalid encoding or is outside supported form limits");
        visit(name, password.value);
        ++count;
    }
    if (mysql_errno(db))
        throw runtime_error("Error reading user_legacy");
    return count;
}

bool hash_password(string_view password, char* hash) {
    return crypto_pwhash_str_alg(hash, password.data(), password.size(),
                                 crypto_pwhash_OPSLIMIT_INTERACTIVE, crypto_pwhash_MEMLIMIT_INTERACTIVE,
                                 crypto_pwhash_ALG_ARGON2ID13) == 0;
}

Result insert_user(MYSQL* db, string_view name, string_view hash) {
    constexpr char sql[] = "INSERT INTO `user` (username, password_hash) VALUES (?, ?)";
    Statement stmt(mysql_stmt_init(db), mysql_stmt_close);
    MYSQL_BIND args[] = {text_param(name), text_param(hash)};
    if (!stmt || mysql_stmt_prepare(stmt.get(), sql, sizeof(sql) - 1) ||
        mysql_stmt_bind_param(stmt.get(), args))
        return Result::Error;
    if (mysql_stmt_execute(stmt.get()))
        return mysql_stmt_errno(stmt.get()) == ER_DUP_ENTRY ? Result::Duplicate : Result::Error;
    return mysql_stmt_affected_rows(stmt.get()) == 1 ? Result::Success : Result::Error;
}

Result read_hash(MYSQL* db, string_view name, char* hash) {
    constexpr char sql[] = "SELECT password_hash FROM `user` WHERE username = ?";
    Statement stmt(mysql_stmt_init(db), mysql_stmt_close);
    MYSQL_BIND arg = text_param(name);
    MYSQL_BIND output{};
    unsigned long length = 0;
    bool is_null = false;
    output.buffer_type = MYSQL_TYPE_STRING;
    output.buffer = hash;
    output.buffer_length = crypto_pwhash_STRBYTES - 1;
    output.length = &length;
    output.is_null = &is_null;
    if (!stmt || mysql_stmt_prepare(stmt.get(), sql, sizeof(sql) - 1) ||
        mysql_stmt_bind_param(stmt.get(), &arg) || mysql_stmt_execute(stmt.get()) ||
        mysql_stmt_bind_result(stmt.get(), &output))
        return Result::Error;
    const int status = mysql_stmt_fetch(stmt.get());
    if (status == MYSQL_NO_DATA)
        return Result::Invalid;
    if (status || is_null || !length || length >= crypto_pwhash_STRBYTES || memchr(hash, 0, length))
        return Result::Error;
    hash[length] = '\0';
    return Result::Success;
}
}

UserStore::UserStore(ConnPool& pool) : pool_(pool) {
    auto db = pool_.acquire();
    if (!db)
        throw runtime_error("MySQL unavailable during startup");
    initialize_store(db.get());
}

UserStore::Result UserStore::register_user(string_view name, string_view password) {
    // 线程池在停机时会排空队列，已无写库机会的任务跳过哈希计算。
    if (pool_.stopped())
        return Result::Unavailable;
    char hash[crypto_pwhash_STRBYTES];
    if (!hash_password(password, hash))
        return Result::Error;
    auto db = pool_.acquire();
    return db ? insert_user(db.get(), name, hash) : Result::Unavailable;
}

UserStore::Result UserStore::login(string_view name, string_view password) {
    char hash[crypto_pwhash_STRBYTES];
    // 哈希计算不占用数据库连接。
    {
        auto db = pool_.acquire();
        if (!db)
            return Result::Unavailable;
        auto result = read_hash(db.get(), name, hash);
        if (result != Result::Success)
            return result;
    }
    return crypto_pwhash_str_verify(hash, password.data(), password.size()) == 0
        ? Result::Success : Result::Invalid;
}

void UserStore::migrate_legacy(LegacySource source) {
    auto writer = open_migration_connection();
    initialize_store(writer.get());
    if (mysql_query(writer.get(), "SELECT 1 FROM `user` LIMIT 1"))
        throw runtime_error("Cannot check migration target");
    Rows target(mysql_store_result(writer.get()), mysql_free_result);
    if (!target || mysql_num_rows(target.get()) != 0)
        throw runtime_error("Migration requires an empty user table");

    auto reader = open_migration_connection();
    // 流式读取期间，逐行哈希可能使 MySQL 阻塞在发送结果集上。
    // wait_timeout 只保护已经空闲的会话，这里单独给读会话留出相同的发送预算。
    if (mysql_query(reader.get(), "SET SESSION net_write_timeout = "
                                  "CAST(GREATEST(@@SESSION.net_write_timeout, 28800) AS UNSIGNED)"))
        throw runtime_error("Cannot configure legacy snapshot send timeout");
    if (mysql_query(reader.get(), "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ") ||
        mysql_query(reader.get(), "START TRANSACTION READ ONLY"))
        throw runtime_error("Cannot start legacy snapshot");
    size_t expected;
    {
        unordered_set<string> names;
        expected = read_legacy(reader.get(), source, [&](const string& name, string_view) {
            if (!names.insert(name).second)
                throw runtime_error("Duplicate username after legacy conversion");
        });
    }

    if (mysql_query(writer.get(), "START TRANSACTION"))
        throw runtime_error("Cannot start user migration");
    try {
        const size_t written = read_legacy(reader.get(), source, [&](string_view name, string_view password) {
            char hash[crypto_pwhash_STRBYTES];
            if (!hash_password(password, hash) || insert_user(writer.get(), name, hash) != Result::Success)
                throw runtime_error("Cannot migrate account. Check target table and permissions.");
        });
        if (written != expected)
            throw runtime_error("Incomplete legacy snapshot: row count changed between reads");
    } catch (...) {
        mysql_rollback(writer.get());
        throw;
    }
    // 两遍均正常读到 EOF，关闭独占连接即可结束只读快照，无需额外的 COMMIT 应答。
    reader.reset();
    if (mysql_commit(writer.get()))
        throw runtime_error("Migration commit not confirmed. Verify target before retrying.");
}
