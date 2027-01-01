#include <mysql.h>

extern "C" bool __real_mysql_commit(MYSQL* db);

// 在临时库完成真实提交，但让调用方收到失败结果，模拟提交确认丢失。
extern "C" bool __wrap_mysql_commit(MYSQL* db) {
    __real_mysql_commit(db);
    return true;
}
