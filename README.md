# TinyWebServer-Cpp

借鉴了[TinyWebServer](https://github.com/qinguoyi/TinyWebServer)这个项目

改善了编码风格，进行了一定的改良和创新

--- 

## 构建和验证

需要 Linux、CMake 3.16+、支持 C++17 的编译器、MySQL 8 客户端开发库、pkg-config 和 libsodium 1.0.15+。Ubuntu 下的开发包包括 `libmysqlclient-dev` 和 `libsodium-dev`。CMake 通过 pkg-config 查找 `mysqlclient` 和 `libsodium`，通过 `Threads` 查找线程库。

在 C++ 仓库根目录的同一个 Bash 终端中执行以下示例。单配置生成器未指定类型时默认使用 Debug，可通过 `compile_commands.json` 核对实际编译选项。

构建和联调循环在子 Shell 中执行，任一步失败都会停止后续步骤并返回该步的退出码，当前终端仍可使用。CTest 在对应构建目录内运行，兼容 CMake 3.16。其中 `readme_commands` 测试使用 Bash 和 awk 检查本文示例的工作目录、执行顺序和退出码。

```bash
cpp_build="$(mktemp -d)" && (
    for mode in Debug Release; do
        cmake -S . -B "$cpp_build/$mode" -DCMAKE_BUILD_TYPE="$mode" || exit "$?"
        cmake --build "$cpp_build/$mode" --parallel || exit "$?"
        (cd "$cpp_build/$mode" && ctest --output-on-failure) || exit "$?"
    done
)
```

如果刚克隆的仓库中 `build/` 只有静态资源，也可在该目录执行 `cmake .. -DCMAKE_BUILD_TYPE=Release && make`。下文的路径按独立构建目录编写。有旧路径的 CMake 缓存时请使用独立目录，保留 `build/root/`。

独立构建时，`TinyWebServer` 和 `http_test` 都依赖 `web_resources`。只改页面也可以单独运行 `cmake --build "$cpp_build/Release" --target web_resources`。每次同步都会检查 `build/root/`，补齐输出目录中缺失的资源并复制有变化的文件，无需重新链接程序。

同步前会检查所有输出路径的冲突。源文件改名或删除后，只清理清单记录且内容未被另行修改的旧副本，以及同步时创建、现已废弃的空目录。文件和目录可以双向切换。如果用户文件或已有目录阻碍切换，构建会报错并保留这些内容。仍与源文件同名的副本以源文件为准。若需自行维护站点，请使用 `-r` 指向单独目录。

清单和同步记录位于构建目录的 `CMakeFiles/` 下。待发布文件和替换前的副本放在输出 `root/` 旁的 `.tws-web-*` 临时目录中。同步中断后，请保留这两处记录并重新构建 `web_resources`。重试时会根据摘要撤销尚未提交且未经改写的副本，再同步当前源文件。`web_root_contents` 遇到未完成的同步会报错，只校验、不执行修复。升级前已经残留且没有清单记录的文件或目录，需要手动核对归属。

安装 Python 3、`mysql` 和 `mysqld` 后，可运行联调测试。脚本在私有临时目录初始化 MySQL 8，禁用数据库网络监听，生成随机应用口令，结束后自动清理。默认覆盖旧表迁移、部分连接失效、注册期间停机和并发日志。`--full` 还会检查慢注册排队超时、重复停机信号、流水线下载排空、HTTP 行为和两种并发模型下的四种触发模式。

```bash
(
    for mode in Debug Release; do
        python3 -B tests/database_integration.py "$cpp_build/$mode/TinyWebServer" --full || exit "$?"
    done
)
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

用户名按表单解码后的字节匹配，区分大小写。用户名和密码各接受 1 至 100 字节，禁止控制字符。密码使用 libsodium 的 Argon2id 接口独立加盐。计算哈希时不占用池内连接，每个并行哈希约需 64 MiB，请按可用内存配置 `-t`。上游需为账户请求提供 HTTPS，服务本身只处理 HTTP。

连接池优先使用健康的空闲连接。检测到失效连接后释放句柄并保留空缺，其他连接都在使用时才按需重建。每次借用至多新建一次，池内同时只允许一个重连操作，失败后等待 100 毫秒才允许再次重连。已有连接归还时仍可立即借用。池内等待预算默认为 1 秒，正在执行的 MySQL 调用另受客户端超时控制。无法借用时账户请求返回 503，SQL 操作失败返回 500，不重放执行结果未知的写操作。

## 从旧版明文表离线迁移

迁移工具要求显式指定 `--source`，所选模式同时应用于旧表的 `username` 和 `passwd`。缺少或误写参数时工具在连接数据库前退出。使用 `migrate_users --help` 查看用法。

| 旧表来源 | 迁移命令 | 字段处理 |
| --- | --- | --- |
| 原版网页直接写入的表单编码值 | `"$cpp_build/Release/migrate_users" --source form` | 与登录表单共用解码器，`+` 还原为空格，百分号转义只解码一层 |
| 已经解码的值或手工录入的原始值 | `"$cpp_build/Release/migrate_users" --source raw` | 按二进制读取两列，跳过字符集转换，`+` 和 `%20` 等字面量保持不变 |

`raw` 要求旧表中的字节与当前登录表单解码后的字节一致。即使旧列声明为 `latin1`，只要实际写入的是 UTF-8 字节，就能按原值迁移。若旧值确实使用其他字符集，而新客户端提交 UTF-8，请先在离线副本上按实际编码将两列转为 UTF-8，核对转换后的字节长度和重名情况。工具不会猜测编码。

若表内混有两种来源，先依据导入记录在离线副本中统一格式并核验。仅凭是否包含 `+` 或 `%` 无法判断来源。工具要求目标表为空，不能分批用两种模式向同一张目标表追加。

1. 停止旧服务及其他写入方，确认目标库和备份可恢复。核实来源、提前处理重名或需重置密码的账户。以下 SQL 均由管理员在目标库执行。
2. 执行 `RENAME TABLE user TO user_legacy;`，再执行 [cgi-mysql/schema.sql](cgi-mysql/schema.sql) 创建空的目标表。使用单独的迁移账户，授予旧表 `SELECT` 和新表 `SELECT, INSERT` 权限。应用账户不应有旧表权限。
3. 将上述环境变量临时指向迁移账户，只运行表中与来源匹配的一条命令。工具使用两个独占连接，将各自的 `wait_timeout` 设为至少 8 小时，不改全局设置或服务连接池。工具在同一个只读快照中流式读取两遍，先检查字段长度、控制字符、表单转义及重名，仅保留去重用的用户名集合，再逐行计算哈希并用独立事务写入目标表。
   两遍均读完且行数一致后，工具关闭只读连接并提交写事务。读取中断、行数不符、哈希或插入失败会回滚写入。若提示 `Migration commit not confirmed`，写事务可能已提交，须先核对目标表再决定是否重试。
4. 对比两表行数，恢复应用账户配置，使用原始输入核对旧用户登录后的页面，覆盖空格、中文和转义符号，并验证注册和重启登录。登录失败页也可能使用 HTTP 200。若需回滚且新表尚未接收业务写入，停服后执行 `RENAME TABLE user TO user_migration_check, user_legacy TO user;`，再恢复旧版服务和相应权限。已有新写入时先核对并保留这些数据。
5. 验收后撤销迁移权限，按保留策略安全处置明文旧表、备份和历史日志，轮换曾写入源码或日志的数据库口令，对可能泄露的用户密码安排重置。工具不会删除旧表或历史文件。

## HTTP 请求与连接关闭

HTTP/1.1 请求带有 `Expect: 100-continue` 和正的 `Content-Length` 时，服务器在完整校验请求头后发送一次 `100 Continue`，允许客户端开始发送正文。已经收到部分或全部正文时，或者正文长度为零时，省略中间响应。超过 64 KiB 的正文直接返回 413，不支持的期望返回 417。中间响应不结束请求，最终响应仍按原请求的长连接设置处理。

正常运行时，默认 `-o 0` 在最后一个响应写完后直接关闭连接。`-o 1` 在全部响应字节交给内核后关闭写方向，使用 epoll 等待对端关闭发送方向，最长 1 秒。等待期间丢弃后续输入，其他连接继续工作。两个模式均不启用会阻塞事件循环的内核 `SO_LINGER`。

## 任务超时与停机

正常运行时，等待读写就绪的空闲期限为 15 秒。每次派发任务后最多排队 15 秒，过期未领取的任务跳过处理并回收连接，不再执行注册写入。已领取的任务从领取时起单独计时，执行超过 15 秒时服务可停止该连接的网络读写。已经发给 MySQL 的写入仍可能提交，客户端没有收到注册结果时应先核对账户状态，再决定是否重试。

收到 SIGTERM 或 SIGINT 时，服务关闭监听和空闲连接，停止派发后续长连接请求。仍在等待正文的连接也会关闭，包括已返回 `100 Continue` 但正文尚未收齐的请求。已派发且未过期的任务可继续使用数据库和工作线程。停机前发出的响应头可能仍标记为 keep-alive。

Proactor 和 Reactor 都会继续处理完成通知和可写事件。停机期间无论 `-o` 取值如何，当前响应写完后都会关闭写方向，使用 epoll 分批读取并丢弃后续流水线数据，等待对端关闭发送方向，最长 1 秒。该等待计入首次停止信号触发的 **5 秒排空期限**。

连接全部回收后，服务立即结束排空。到期时取消尚未执行的任务，停止在途网络读写，唤醒数据库等待者，再等待工作线程结束并排空日志。已开始的数据库操作与日志写入可能额外耗时。重复的 SIGTERM 或 SIGINT 不延长期限，也不会中断最后的线程回收和日志排空。

## 日志与队列

默认同步写入，`-w 1` 使用异步写线程，`-l 1` 关闭日志。日志位于进程工作目录，按本地日期命名为 `YYYY_MM_DD_ServerLog`。每天首个文件使用原名，同一进程内每写满 800000 条切换至 `.1`、`.2` 等分卷。重启后从当天原文件追加，行数重新计数。

- 每条日志最多 2000 字节（含时间、级别、截断标记和换行）。格式化正文恰好达到上限时完整保留。超出时先为 `[truncated]` 和换行保留空间，再退到完整的 UTF-8 码点边界。调用方应提供有效的 UTF-8 文本。格式化失败记录 `[format error]`。轮转失败时继续使用旧文件，文件不可写时改用标准错误流，后续写入会重试。
- 异步队列可容纳 800 条。队满时生产者等待空位，写入慢会延长调用耗时。可通过 `Log::get_instance()->full_waits()` 查询等待次数，停机时若有等待也会输出到标准错误流。通用队列的 `push` 在队满时立即返回失败，`wait_push` 才会等待。
- `flush()` 等待之前的记录完成系统写入，不执行磁盘同步。收到 SIGTERM 或 SIGINT 后，服务先回收工作线程，再排空日志队列、回收写线程并关闭文件。

以下命令单独运行日志和队列测试，无需数据库。

```bash
(cd "$cpp_build/Debug" && ctest -R 'queue_|log_' --output-on-failure)
```

## 运行参数

`TinyWebServer --help` 或 `TinyWebServer -h` 可直接查看参数，无需连接数据库。无效数字、未知选项和多余的位置参数会在启动前被拒绝。

| 选项 | 取值 | 默认值 |
| --- | --- | --- |
| `-p` | 监听端口 1–65535 | 81 |
| `-c` | MySQL 连接池容量 1–1024 | 8 |
| `-t` | 工作线程数 1–1024 | 8 |
| `-a` | 0 Proactor，1 Reactor | 0 |
| `-m` | 监听与连接的触发组合，0 LT/LT，1 LT/ET，2 ET/LT，3 ET/ET | 0 |
| `-o` | 0 直接关闭，1 写完后非阻塞等待对端关闭，最长 1 秒 | 0 |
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
