# TinyWebServer-Cpp

借鉴了[TinyWebServer](https://github.com/qinguoyi/TinyWebServer)这个项目

改善了编码风格，进行了一定的改良和创新

--- 

## 构建和验证

使用 Linux、CMake 3.16+、C++17、MySQL 8 客户端开发库、pkg-config 和 libsodium 1.0.15+。Ubuntu 下的开发包包括 `libmysqlclient-dev` 和 `libsodium-dev`。从 C++ 仓库根目录构建，保留 `build/root/` 中的静态资源。

```bash
cpp_build="$(mktemp -d)"
cmake -S . -B "$cpp_build"
cmake --build "$cpp_build" --parallel
ctest --test-dir "$cpp_build" --output-on-failure
```

如果是刚克隆的仓库，`build/` 下只有静态资源，也可以直接用 Make 构建。若该目录已有其他路径生成的 CMake 缓存，请使用上面的独立构建目录。

```bash
cpp_build="$PWD/build"
(cd build/ && cmake .. && make)
```

安装 Python 3、`mysql` 和 `mysqld` 后，可一条命令验证数据库、HTTP 和并发行为。脚本在私有临时目录初始化 MySQL 8，禁用数据库网络监听，生成随机应用口令，测试结束自动停止进程并清理数据。省略 `--full` 时执行数据库、账户和并发日志测试。

```bash
python3 -B tests/database_integration.py "$cpp_build/TinyWebServer" --full
```

## 数据库与凭据

新库由管理员创建，并在目标库执行 [cgi-mysql/schema.sql](cgi-mysql/schema.sql)。应用账户仅需目标库 `user` 表的 `SELECT` 和 `INSERT` 权限。服务启动时检查库、表和用户名唯一索引，空表可用。旧版明文表需先离线迁移。

| 环境变量 | 用途 |
| --- | --- |
| `TWS_DB_USER` | 必填，本机 MySQL 应用账户 |
| `TWS_DB_PASSWORD_FILE` | 推荐使用的单行口令文件，放在网站和仓库外，限制为服务账户可读 |
| `TWS_DB_PASSWORD` | 也可由部署环境直接注入口令，与口令文件二选一 |
| `TWS_DB_NAME` | 默认 `tiny_web_server` |
| `MYSQL_UNIX_PORT` | 可选，本机 MySQL Unix 套接字路径，默认使用客户端配置 |

以下示例假设已准备好应用账户、库表和口令文件。进程从工作目录下的 `root/` 读取页面。

```bash
export TWS_DB_USER=tws_app
export TWS_DB_PASSWORD_FILE=/run/secrets/tws-db-password
(cd build && "$cpp_build/TinyWebServer" -p 9006 -l 1)
```

用户名按表单解码后的字节匹配，区分大小写。用户名和密码各接受 1 至 100 字节，禁止控制字符。密码使用 libsodium 的 Argon2id 接口独立加盐。计算哈希时不占用池内连接，每个并行哈希约需 64 MiB，请按可用内存配置 `-t`。连接池最多等待 1 秒，超时或重连失败返回 HTTP 503，SQL 操作失败返回 500。上游需为账户请求提供 HTTPS，服务本身只处理 HTTP。

## 从旧版明文表离线迁移

1. 停止旧服务及其他写入方，确认目标库和备份可恢复。检查旧表的 `username` 和 `passwd` 值符合上述表单限制，提前处理重名或需重置密码的账户。以下 SQL 均由管理员在目标库执行。
2. 执行 `RENAME TABLE user TO user_legacy;`，再执行 [cgi-mysql/schema.sql](cgi-mysql/schema.sql) 创建空的目标表。使用单独的迁移账户，授予旧表 `SELECT` 和新表 `SELECT, INSERT` 权限。应用账户不应有旧表权限。
3. 将上述环境变量临时指向迁移账户，运行 `"$cpp_build/migrate_users"`。工具用两条连接逐行读取旧表，在一个事务内写入新表。读取、哈希或插入失败会回滚。提交时断线需先核对目标表，避免盲目重跑。
4. 对比两表的行数，恢复应用账户配置，验证旧用户登录、注册和重启登录。若需回滚且新表尚未接收业务写入，停服后执行 `RENAME TABLE user TO user_migration_check, user_legacy TO user;`，再恢复旧版服务和相应权限。已有新写入时先核对并保留这些数据。
5. 验收后撤销迁移权限，按保留策略安全处置明文旧表、备份和历史日志，轮换曾写入源码或日志的数据库口令，对可能泄露的用户密码安排重置。工具不会删除旧表或历史文件。

## 日志与队列

默认同步写入，`-w 1` 使用异步写线程，`-l 1` 关闭日志。日志位于进程工作目录，按本地日期命名为 `YYYY_MM_DD_ServerLog`。每天首个文件使用原名，同一进程内每写满 800000 条切换至 `.1`、`.2` 等分卷。重启后从当天原文件追加，行数重新计数。

- 每条日志最多 2000 字节（含时间、级别和换行）。超长正文以 `[truncated]` 结尾，格式化失败记录 `[format error]`。轮转失败时继续使用旧文件，文件不可写时改用标准错误流，后续写入会重试。
- 异步队列可容纳 800 条。队满时生产者等待空位，写入慢会延长调用耗时。可通过 `Log::get_instance()->full_waits()` 查询等待次数，停机时若有等待也会输出到标准错误流。通用队列的 `push` 在队满时立即返回失败，`wait_push` 才会等待。
- `flush()` 等待之前的记录完成系统写入，不执行磁盘同步。收到 SIGTERM 或 SIGINT 后，服务先回收工作线程，再排空日志队列、回收写线程并关闭文件。

使用 `ctest --test-dir "$cpp_build" -R 'queue_|log_' --output-on-failure` 单独运行日志和队列测试，无需数据库。

## 运行参数

```bash
./TinyWebServer [-p port] [-w write_log] [-m trig_mode] [-o opt_linger] [-c conn_pool_size] [-t thread_pool_size] [-l close_log] [-a actor_pattern]
```

* -p，自定义端口号
	* 默认81
* -w，选择日志写入方式，默认同步写入
	* 0，同步写入
	* 1，异步写入
* -m，listenfd和connfd的模式组合，默认使用LT + LT
	* 0，表示使用LT + LT
	* 1，表示使用LT + ET
    * 2，表示使用ET + LT
    * 3，表示使用ET + ET
* -o，优雅关闭连接，默认不使用
	* 0，不使用
	* 1，使用
* -c，数据库连接池容量
	* 默认为8
* -t，线程池容量
	* 默认为8
* -l，关闭日志，默认打开
	* 0，打开日志
	* 1，关闭日志
* -a，选择反应堆模型，默认Proactor
	* 0，Proactor模型
	* 1，Reactor模型

---

[TinyWebServer-Rust](https://github.com/Flamel-NW/TinyWebServer-Rust): 一个Rust实现的简易版本
