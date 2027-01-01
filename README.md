# TinyWebServer-Cpp

借鉴了[TinyWebServer](https://github.com/qinguoyi/TinyWebServer)这个项目

改善了编码风格，进行了一定的改良和创新

--- 

## 构建和验证

需要 Linux、CMake 3.16+、支持 C++17 的编译器、MySQL 8 客户端开发库、pkg-config 和 libsodium 1.0.15+。Ubuntu 下的开发包包括 `libmysqlclient-dev` 和 `libsodium-dev`。CMake 通过 pkg-config 查找 `mysqlclient` 和 `libsodium`，通过 `Threads` 查找线程库。

在 C++ 仓库根目录执行以下命令。单配置生成器未指定类型时默认使用 Debug，可通过 `compile_commands.json` 核对实际编译选项。

```bash
cpp_build="$(mktemp -d)"
for mode in Debug Release; do
    cmake -S . -B "$cpp_build/$mode" -DCMAKE_BUILD_TYPE="$mode" &&
    cmake --build "$cpp_build/$mode" --parallel &&
    ctest --test-dir "$cpp_build/$mode" --output-on-failure || break
done
```

如果刚克隆的仓库中 `build/` 只有静态资源，也可在该目录执行 `cmake .. -DCMAKE_BUILD_TYPE=Release && make`。下文的路径按独立构建目录编写。有旧路径的 CMake 缓存时请使用独立目录，保留 `build/root/`。

安装 Python 3、`mysql` 和 `mysqld` 后，可运行联调测试。脚本在私有临时目录初始化 MySQL 8，禁用数据库网络监听，生成随机应用口令，结束后自动清理。省略 `--full` 时仅验证数据库、账户和并发日志。

```bash
for mode in Debug Release; do
    python3 -B tests/database_integration.py "$cpp_build/$mode/TinyWebServer" --full || break
done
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

以下示例假设已准备好应用账户、库表和口令文件。独立构建时 CMake 将 `build/root/` 复制到可执行文件旁的 `root/`。服务通过 Linux 的 `/proc/self/exe` 定位该目录，可从任意工作目录启动。部署时一起复制二进制和 `root/`，或用 `-r /path/to/pages` 指定其他目录。相对的 `-r` 路径按启动目录解析。

```bash
export TWS_DB_USER=tws_app
export TWS_DB_PASSWORD_FILE=/run/secrets/tws-db-password
"$cpp_build/Release/TinyWebServer" -p 9006 -l 1
```

另开终端执行 `curl --http1.1 -i http://127.0.0.1:9006/`，应收到 HTTP 200 和 `judge.html` 的内容。

用户名按表单解码后的字节匹配，区分大小写。用户名和密码各接受 1 至 100 字节，禁止控制字符。密码使用 libsodium 的 Argon2id 接口独立加盐。计算哈希时不占用池内连接，每个并行哈希约需 64 MiB，请按可用内存配置 `-t`。连接池最多等待 1 秒，超时或重连失败返回 HTTP 503，SQL 操作失败返回 500。上游需为账户请求提供 HTTPS，服务本身只处理 HTTP。

## 从旧版明文表离线迁移

1. 停止旧服务及其他写入方，确认目标库和备份可恢复。检查旧表的 `username` 和 `passwd` 值符合上述表单限制，提前处理重名或需重置密码的账户。以下 SQL 均由管理员在目标库执行。
2. 执行 `RENAME TABLE user TO user_legacy;`，再执行 [cgi-mysql/schema.sql](cgi-mysql/schema.sql) 创建空的目标表。使用单独的迁移账户，授予旧表 `SELECT` 和新表 `SELECT, INSERT` 权限。应用账户不应有旧表权限。
3. 将上述环境变量临时指向迁移账户，运行 `"$cpp_build/Release/migrate_users"`。工具用两条连接逐行读取旧表，在一个事务内写入新表。读取、哈希或插入失败会回滚。提交时断线需先核对目标表，避免盲目重跑。
4. 对比两表的行数，恢复应用账户配置，验证旧用户登录、注册和重启登录。若需回滚且新表尚未接收业务写入，停服后执行 `RENAME TABLE user TO user_migration_check, user_legacy TO user;`，再恢复旧版服务和相应权限。已有新写入时先核对并保留这些数据。
5. 验收后撤销迁移权限，按保留策略安全处置明文旧表、备份和历史日志，轮换曾写入源码或日志的数据库口令，对可能泄露的用户密码安排重置。工具不会删除旧表或历史文件。

## 日志与队列

默认同步写入，`-w 1` 使用异步写线程，`-l 1` 关闭日志。日志位于进程工作目录，按本地日期命名为 `YYYY_MM_DD_ServerLog`。每天首个文件使用原名，同一进程内每写满 800000 条切换至 `.1`、`.2` 等分卷。重启后从当天原文件追加，行数重新计数。

- 每条日志最多 2000 字节（含时间、级别和换行）。超长正文以 `[truncated]` 结尾，格式化失败记录 `[format error]`。轮转失败时继续使用旧文件，文件不可写时改用标准错误流，后续写入会重试。
- 异步队列可容纳 800 条。队满时生产者等待空位，写入慢会延长调用耗时。可通过 `Log::get_instance()->full_waits()` 查询等待次数，停机时若有等待也会输出到标准错误流。通用队列的 `push` 在队满时立即返回失败，`wait_push` 才会等待。
- `flush()` 等待之前的记录完成系统写入，不执行磁盘同步。收到 SIGTERM 或 SIGINT 后，服务先回收工作线程，再排空日志队列、回收写线程并关闭文件。

使用 `ctest --test-dir "$cpp_build/Debug" -R 'queue_|log_' --output-on-failure` 单独运行日志和队列测试，无需数据库。

## 运行参数

`TinyWebServer --help` 或 `TinyWebServer -h` 可直接查看参数，无需连接数据库。无效数字、未知选项和多余的位置参数会在启动前被拒绝。

| 选项 | 取值 | 默认值 |
| --- | --- | --- |
| `-p` | 监听端口 1–65535 | 81 |
| `-c` | MySQL 连接池容量 1–1024 | 8 |
| `-t` | 工作线程数 1–1024 | 8 |
| `-a` | 0 Proactor，1 Reactor | 0 |
| `-m` | 监听与连接的触发组合，0 LT/LT，1 LT/ET，2 ET/LT，3 ET/ET | 0 |
| `-o` | 0 关闭 SO_LINGER，1 启用 | 0 |
| `-w` | 0 同步日志，1 异步日志 | 0 |
| `-l` | 0 保留日志，1 关闭日志 | 0 |
| `-r`、`--root` | 静态资源目录 | 可执行文件旁的 `root/` |

## 本机性能验证

安装 `wrk` 后，可用以下命令比较不同构建的吞吐量、延迟和内存占用。脚本自行准备隔离的 MySQL 测试库，串行运行各版本和两种并发模型，固定使用 ET/ET、8 个工作线程和关闭日志的配置。请避免同时运行其他负载。

```bash
python3 -B tests/benchmark.py "$cpp_build/Debug/TinyWebServer" "$cpp_build/Release/TinyWebServer" \
    --clients 128 --seconds 4 --rounds 3
```

测试对象是回环地址上的 HTTP/1.1 首页长连接。每轮重新启动服务，检查首页内容，记录空闲 RSS 和单连接延迟，再以目标并发预热 1 秒并计时。输出 JSON 行及各指标的轮次中位数。延迟单位为微秒，RSS 单位为 KiB。`peak_kib` 为每隔约 50 毫秒采样的最大服务进程 RSS，`loop_cpu_us` 为主线程在计时区间消耗的 CPU 时间除以完成请求数，排除工作线程和等待时间。具体结果受运行环境影响。

---

[TinyWebServer-Rust](https://github.com/Flamel-NW/TinyWebServer-Rust): 一个Rust实现的简易版本
