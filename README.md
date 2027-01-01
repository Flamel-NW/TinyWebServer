# TinyWebServer

[仓库首页](https://github.com/Flamel-NW/TinyWebServer) · [C++ 版（`master`）](https://github.com/Flamel-NW/TinyWebServer/tree/master) · **[Rust 版（`rust`）](https://github.com/Flamel-NW/TinyWebServer/tree/rust)**

Rust 版是面向 Linux 的 HTTP/1.1 服务器。它使用 epoll 和有界线程池，支持 Proactor、Reactor、静态文件下载、MySQL 注册登录、同步与异步日志。两种语言的实现共用页面、请求格式和账户表结构。

## 构建和验证

需要 Linux、近期稳定版 Rust 与 Cargo、系统链接器和 libsodium 1.0.15+ 开发库。Ubuntu 可安装 `build-essential` 和 `libsodium-dev`。项目使用 Rust 2021，直接依赖 `nix`、`mysql` 和 `zeroize`，数据库驱动通过本机 Unix 套接字连接 MySQL 8。

在 `rust` 分支的仓库根目录执行以下命令。单元测试和查看帮助无需启动 MySQL。

```bash
cargo test --locked &&
cargo build --locked --release --bins --examples &&
target/release/main --help
```

以下命令按 Cargo 默认的 `target/` 编写。如果设置了 `CARGO_TARGET_DIR`，请相应调整可执行文件路径。

### 自动联调

另需 Python 3、`mysql` 和 `mysqld`。脚本在临时目录初始化仅使用 Unix 套接字的 MySQL 8 实例，生成随机测试凭据，退出时停止服务并清理数据。无需准备应用库或手工设置环境变量。

```bash
python3 -B tests/database_integration.py target/release/main --full
```

默认检查配置、表结构、连接恢复、旧表迁移、并发注册、监听重试、在途请求和日志。`--full` 还检查慢任务排队、队满续写、重复停止信号、文件大小限制、完整下载，以及两种并发模型下的四种触发组合。队满测试使用同一构建目录下的 `examples/small_queue`。可追加 `--peer /path/to/TinyWebServer`，让两个版本轮流注册账户、核对登录和重名页面。另一个版本也需部署配套的静态资源。

## 启动服务

管理员先创建目标库并在其中执行 [cgi-mysql/schema.sql](cgi-mysql/schema.sql)。应用账户只需目标库 `user` 表的 `SELECT` 和 `INSERT` 权限。启动时检查表结构和用户名唯一索引，可使用空表。已有兼容的 C++ 版账户表可直接复用。

| 环境变量 | 用途 |
| --- | --- |
| `TWS_DB_USER` | MySQL 应用账户，必填 |
| `TWS_DB_PASSWORD_FILE` | 推荐使用的单行 UTF-8 口令文件，放在仓库和站点外，仅允许服务账户读取 |
| `TWS_DB_PASSWORD` | 由部署环境直接注入的口令，与口令文件二选一 |
| `TWS_DB_NAME` | 数据库名，默认 `tiny_web_server` |
| `MYSQL_UNIX_PORT` | 本机 MySQL 套接字，默认 `/run/mysqld/mysqld.sock` |

以下示例假设应用账户和口令文件已准备好。服务监听所有 IPv4 接口，示例选用非特权端口。

```bash
export TWS_DB_USER=tws_app
export TWS_DB_PASSWORD_FILE=/run/secrets/tws-db-password
target/release/main -p 9006 -l 1
```

另开终端执行 `curl --http1.1 -i http://127.0.0.1:9006/`，应收到 200 和 [judge.html](root/judge.html) 的内容。使用 Ctrl+C 或 SIGTERM 停止服务。

### 运行参数

| 选项 | 取值 | 默认值 |
| --- | --- | --- |
| `-p` | 监听端口 1–65535 | 81 |
| `-c` | MySQL 连接池容量 1–1024 | 8 |
| `-t` | 工作线程数 1–1024 | 8 |
| `-a` | 0 Proactor，1 Reactor | 0 |
| `-m` | 监听和连接的触发模式，0 LT/LT，1 LT/ET，2 ET/LT，3 ET/ET | 0 |
| `-o` | 0 直接关闭，1 写完后非阻塞等待对端关闭，最多 1 秒 | 0 |
| `-w` | 0 同步日志，1 异步日志 | 0 |
| `-l` | 0 保留日志，1 关闭日志 | 0 |
| `-r`、`--root` | 静态资源目录，相对路径按启动目录解析 | 可执行文件旁的 `root/` |
| `-h`、`--help` | 查看帮助并退出 | |

### 资源部署与路由

[构建脚本](build.rs) 在构建目录的 `root` 不存在时创建指向源码 [root/](root/) 的软链接，已有站点保持原样。开发时直接修改源码页面即可。独立部署时将 `main` 和仓库中的实际 `root/` 目录一起复制，或通过 `-r` 指定站点。仅复制构建目录的软链接会依赖原检出路径。

服务启动时打开根目录，整体替换后需重启。子路径按目录描述符逐级打开，不跟随软链接。仅提供具有其他用户读权限的普通文件，例如权限为 `0644` 的页面。小于等于 4096 字节的文件随响应头一起缓冲，大文件使用 `sendfile` 续传未写完的部分。

| 请求 | 响应内容 |
| --- | --- |
| GET 或 POST `/`、`/0`、`/1` | 首页、注册页、登录页 |
| POST `/3CGISQL.cgi` | 注册成功返回登录页，重名返回 `registerError.html` |
| POST `/2CGISQL.cgi` | 登录成功返回 `welcome.html`，失败返回 `logError.html` |
| GET 或 POST `/5`、`/6`、`/7` | 图片页、视频页、关注页 |
| 其他 GET | 按解码后的路径查找静态文件 |

账户表单使用 `application/x-www-form-urlencoded`，字段为 `user` 和 `password`。两项解码后各为 1 至 100 字节，禁止控制字符。用户名按字节匹配，区分大小写。核对业务结果时应检查页面正文，重名或密码错误也可返回 HTTP 200。

## 连接、队列与停机

- [事件循环](src/server/mod.rs) 为每条连接分配独立编号。Proactor 在事件循环中读写，Reactor 将读写一起交给工作线程。工作线程通过完成队列和 eventfd 批量通知事件循环。每条连接同时最多有一个任务在途。
- [HTTP 解析器](src/request.rs) 支持 GET、POST、长连接、流水线和 `100 Continue`。必须提供一个非空 Host。请求头上限为 16 KiB，正文上限为 64 KiB，超限分别返回 431 和 413。正文以 Content-Length 定界，不支持 Transfer-Encoding。提前拒绝请求时会限时半关闭，保护前一条响应。
- 工作队列容量为 10000。队满时新任务返回 503，Reactor 已开始的响应由事件循环尝试一次非阻塞续写。临时接入失败时暂停监听，按 10 至 250 毫秒递增退避，重挂时重新检查待接入连接。
- 连接期限按单调时钟排序。等待读写、任务排队和开始执行各有 15 秒预算。排队超时的任务跳过执行。执行超时可关闭网络连接，已交给 MySQL 的写入仍可能提交。
- SIGINT 或 SIGTERM 会停止接入和后续请求派发，当前响应最多有 5 秒网络排空时间。写完后半关闭并等待对端最多 1 秒，计入排空期限。重复信号不会延长该期限。到期后停止网络读写、取消未领取任务并唤醒数据库等待者。等待已开始的 SQL 和日志写入可能额外耗时。

## 数据库和迁移

[连接池](src/db/pool.rs) 优先借用健康连接，有缺口且无空闲连接时才重建。每次借用最多重连一次，池内同一时间只允许一次重连，失败后等待 100 毫秒。借用等待预算为 1 秒，MySQL 套接字读写超时为 3 秒。无法借用返回 503，SQL 执行失败返回 500。服务不会自动重放结果未知的写入。

密码通过 libsodium 的 Argon2id 接口独立加盐。哈希计算不占用数据库连接，每个并行哈希约需 64 MiB，请按可用内存配置 `-t`。

### 从旧版明文表离线迁移

1. 停止旧服务和其他写入方，备份并核实旧表中 `username` 和 `passwd` 的实际编码。两列及所有行须使用同一种来源。混合来源请先在离线副本统一格式。
2. 管理员执行 `RENAME TABLE user TO user_legacy;`，再运行 [schema.sql](cgi-mysql/schema.sql) 创建空目标表。临时切换到具有旧表 `SELECT` 和新表 `SELECT, INSERT` 权限的迁移账户。
3. 旧网页写入表单编码值时运行 `target/release/migrate_users --source form`。该模式对两列各解码一次，`+` 转为空格。已经解码或手工写入的字节使用 `target/release/migrate_users --source raw`，保留字面量并跳过字符集转换。原始字节须与新表单解码后的字节一致。
4. 核对两表行数，切回应用账户，用原始输入验证登录，再恢复业务写入。工具保留旧表。若新表尚未接收业务写入，可停服后通过 `RENAME TABLE user TO user_migration_check, user_legacy TO user;` 回退到旧版服务。有新写入时须先核对并保留这些数据。验收后撤销迁移权限，按保留策略处置明文旧表和备份。

[迁移工具](src/db/migration.rs) 在同一只读快照中流式读取两遍，先校验字段和重名，再按行计算哈希并用独立事务写入。读取中断、行数不符或插入失败会回滚。出现 `Migration commit not confirmed` 时，先核对目标表再决定是否重试。

## 日志和使用限制

日志位于启动目录，按本地日期命名为 `YYYY_MM_DD_ServerLog`，每 800000 条切换到下一分卷。已锁定或末尾缺少换行的普通文件会跳过。单条日志最多 2000 字节，超长时按 UTF-8 边界截断。异步队列容量为 800，队满时生产者等待。监听重试由独立线程合并上报。写入失败时尝试回退本次残行并将整条记录重放到标准错误流。

- 服务只处理明文 HTTP。向用户开放账户功能时请在上游配置 HTTPS。登录页仅展示验证结果，静态资源可直接访问，请勿在站点目录存放敏感数据。
- 日志路径若为没有读端的命名管道，启动可能阻塞。请使用普通日志文件，保持标准错误流可写，避免其他程序同时改写活动分卷。
- 注册时重复键错误会显示重名页。自行增加唯一约束或触发器时，其他键冲突也可能触发该页面，建议保留随附表结构。
- 连接中断或超时时，先确认注册结果再决定是否重试，避免把已提交的写入误判为失败。

## 本机性能验证

[性能脚本](tests/benchmark.py) 自建隔离测试库，以 ET/ET、8 个工作线程和关闭日志的配置分别测试两种并发模型。可一次传入多个可执行文件，按轮次轮换测试顺序。第一条命令需要安装 `wrk`，第二条只需联调依赖。

```bash
python3 -B tests/benchmark.py target/release/main --clients 128 --seconds 4 --rounds 3
python3 -B tests/benchmark.py target/release/main --idle-connections 128 --clients 16 --requests 128 --rounds 1
```

第一项测量首页长连接吞吐、延迟和 RSS。第二项在 `-o 1` 下保持空闲长连接，测量短连接从建连、收取完整首页到 EOF 的时间，并检查描述符回收和长连接复用。延迟单位为微秒，RSS 单位为 KiB。

## 原版线程池示例

从仓库根目录执行 `cargo run --locked --example basic`，可在无需运行 MySQL 的情况下体验原来的简化服务。它监听 `0.0.0.0:8080`，`GET /` 返回 `hello.html`，`GET /missing` 返回 404 和 `404.html`，`GET /sleep` 等待约 10 秒返回首页，期间其他工作线程仍能处理请求。
