"""创建仅监听临时 Unix 套接字的 MySQL 8 实例，测试结束后删除测试数据。"""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager, ExitStack
import errno
import fcntl
import http.client
import os
from pathlib import Path
import re
import resource
import select
import secrets
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from urllib.parse import quote_plus, urlencode

from concurrency import HOST, ROOT, fd_count, get_page, server

TESTS = Path(__file__).resolve().parent
ASSETS = ROOT / "root"
SCHEMA = (TESTS.parent / "cgi-mysql/schema.sql").read_text()


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def sql(statement, database="tws_test"):
    cmd = ["mysql", "--no-defaults", "--no-login-paths", "--protocol=SOCKET",
           "--socket=" + os.environ["MYSQL_UNIX_PORT"], "-uroot", "-N", "-B"]
    if database:
        cmd.append(database)
    result = subprocess.run(cmd, input=statement, text=True, capture_output=True, timeout=10)
    # 测试 SQL 含临时口令，不回显语句或客户端错误文本。
    require(result.returncode == 0, "临时数据库 SQL 执行失败")
    return result.stdout.strip()


@contextmanager
def mysql_instance(work):
    data = work / "data"
    sock = work / "mysql.sock"
    os.environ["MYSQL_UNIX_PORT"] = str(sock)
    cmd = ["mysqld", "--no-defaults", "--datadir=" + str(data), "--socket=" + str(sock),
           "--pid-file=" + str(work / "mysql.pid"), "--log-error=" + str(work / "mysql.log"),
           "--tmpdir=" + str(work), "--skip-networking", "--mysqlx=OFF", "--skip-log-bin",
           "--secure-file-priv=NULL", "--performance-schema=OFF", "--innodb-buffer-pool-size=64M"]
    if os.getuid() == 0:
        cmd.append("--user=root")
    if not data.exists():
        subprocess.run([*cmd, "--initialize-insecure"], cwd=work, check=True, timeout=60)
    proc = subprocess.Popen(cmd, cwd=work)
    try:
        for _ in range(200):
            require(proc.poll() is None, "临时 MySQL 启动失败")
            if sock.is_socket():
                try:
                    sql("SELECT 1", None)
                    break
                except RuntimeError:
                    pass
            time.sleep(0.05)
        else:
            raise TimeoutError("临时 MySQL 启动超时")
        yield proc
    finally:
        if proc.poll() is None:
            proc.terminate()
        try:
            proc.wait(timeout=20)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            raise


def expect_failure(binary, message, *args, env=None):
    result = subprocess.run([binary, *args], env=env, capture_output=True, timeout=10)
    require(result.returncode == 1 and message in result.stderr, "没有按预期报告 " + message.decode())
    require(Path(os.environ["TWS_DB_PASSWORD_FILE"]).read_bytes().strip() not in result.stderr,
            "错误输出包含数据库密码")


def post(port, name, password, register=False, barrier=None):
    conn = http.client.HTTPConnection(HOST, port, timeout=15)
    try:
        conn.connect()
        if barrier:
            barrier.wait(timeout=10)
        conn.request("POST", "/3CGISQL.cgi" if register else "/2CGISQL.cgi",
                     urlencode({"user": name, "password": password}),
                     {"Content-Type": "application/x-www-form-urlencoded"})
        reply = conn.getresponse()
        body = reply.read()
        if reply.status != 200:
            return reply.status
        for page in ("welcome", "log", "registerError", "logError"):
            if body == (ASSETS / (page + ".html")).read_bytes():
                return page
        raise RuntimeError("账户响应正文异常")
    finally:
        conn.close()


def check_startup(binary, work, db_password):
    for flag in ("-c", "-t"):
        for invalid in ("0", "-1", "2x", "99999999999999"):
            expect_failure(binary, flag.encode(), flag, invalid)
    for key in ("TWS_DB_NAME", "MYSQL_UNIX_PORT"):
        expect_failure(binary, key.encode(), env={**os.environ, key: os.fsdecode(b"bad-\xff")})
    env = os.environ.copy()
    del env["TWS_DB_PASSWORD_FILE"]
    expect_failure(binary, b"TWS_DB_PASSWORD_FILE", env=env)
    expect_failure(binary, b"MySQL connection failed",
                   env=dict(os.environ, MYSQL_UNIX_PORT=str(work / "absent.sock")))
    sql(f"""CREATE DATABASE tws_test;
        CREATE USER 'tws_app'@'localhost' IDENTIFIED BY '{db_password}';
        GRANT SELECT ON tws_test.* TO 'tws_app'@'localhost';""", None)
    expect_failure(binary, b"Cannot read user table")
    sql("CREATE TABLE user (username VARCHAR(100), passwd VARCHAR(100))")
    expect_failure(binary, b"Cannot read user table")
    sql("RENAME TABLE user TO user_legacy;" + SCHEMA.replace(" PRIMARY KEY", ""))
    expect_failure(binary, b"Incompatible user table")
    sql("DROP TABLE user;" + SCHEMA + "GRANT INSERT ON tws_test.user TO 'tws_app'@'localhost'")
    with server(binary, 0, 0) as (_, port):
        require(post(port, "empty", secrets.token_hex()) == "logError", "空表行为异常")
    print("配置缺失、参数错误、数据库不可用、缺表、旧表、无唯一索引和空表通过", flush=True)


def legacy(rows):
    # 使用十六进制传输合成字段，保持转义符及原始字节不变。
    values = ",".join(f"(X'{n.encode().hex()}', X'{p.encode().hex()}')" for n, p in rows)
    sql("DELETE FROM user_legacy; INSERT INTO user_legacy VALUES " + values)


def check_migration_charset(binary):
    secret = secrets.token_hex(12)
    accounts = [("ascii", secret), ("中文名🌐", secret), ("password+%20", "中文🌐+%20" + secret)]
    expected = sorted(n.encode().hex().upper() for n, _ in accounts)
    for charset, mode in (("latin1", "raw"), ("latin1", "form"), ("utf8mb4", "raw")):
        sql(f"DELETE FROM user_legacy; ALTER TABLE user_legacy CONVERT TO CHARACTER SET {charset}")
        rows = accounts if mode == "raw" else [(quote_plus(n), quote_plus(p)) for n, p in accounts]
        legacy(rows)
        source = sorted(n.encode().hex().upper() + "\t" + p.encode().hex().upper() for n, p in rows)
        query = "SELECT HEX(username), HEX(passwd) FROM user_legacy"
        require(sorted(sql(query).splitlines()) == source, "旧表中的测试字节与预期不符")
        subprocess.run([binary.with_name("migrate_users"), "--source", mode], check=True, timeout=15)
        require(sorted(sql(query).splitlines()) == source, "迁移改变了旧表内容")
        require(sorted(sql("SELECT HEX(username) FROM user").splitlines()) == expected,
                f"{charset}/{mode} 迁移后的用户名与输入字节不一致")
        with server(binary, 0, 0) as (_, port):
            for account in accounts:
                require(post(port, *account) == "welcome", f"{charset}/{mode} 原始输入登录失败")
        sql("DELETE FROM user")
    print("旧表 latin1 和 utf8mb4 字节、表单解码、中文用户名和中文密码登录通过", flush=True)


def check_migration_timeout(binary):
    accounts = [(f"legacy{i:02d}", secrets.token_hex(12)) for i in range(60)]
    legacy(accounts)
    for actor, mode in enumerate(("raw", "form")):
        # 仅修改本脚本启动的临时实例，让新建连接继承 1 秒空闲超时。
        original = int(sql("SELECT @@GLOBAL.wait_timeout"))
        try:
            sql("SET GLOBAL wait_timeout=1")
            subprocess.run([binary.with_name("migrate_users"), "--source", mode], check=True, timeout=60)
            require(sql("SELECT @@GLOBAL.wait_timeout") == "1", "迁移修改了全局超时")
        finally:
            sql(f"SET GLOBAL wait_timeout={original}")
        for table in ("user_legacy", "user"):
            require(sql(f"SELECT username FROM {table} ORDER BY username").splitlines() ==
                    [name for name, _ in accounts], f"{mode} 短超时迁移后 {table} 行不完整")
        with server(binary, actor, 3, extra_args=("-t", "4", "-c", "2")) as (_, port), \
                ThreadPoolExecutor(max_workers=4) as pool:
            pages = list(pool.map(lambda account: post(port, *account), accounts))
            require(pages == ["welcome"] * len(accounts), f"{mode} 短超时迁移后并发登录失败")
        sql("DELETE FROM user")
    print("1 秒空闲超时下 raw 和 form 各 60 行完整迁移、原表保留和全部账户并发登录通过", flush=True)


def check_migration_backpressure(binary):
    # 每行编码后 552 字节，解码后两列各 100 字节。让结果集超过常见的本地套接字缓冲。
    accounts = [("+" * 96 + f"{i:04d}", "&" * 80 + secrets.token_hex(10)) for i in range(512)]
    encoded = [(quote_plus(n), quote_plus(p)) for n, p in accounts]
    sql("ALTER TABLE user_legacy MODIFY username VARCHAR(300), MODIFY passwd VARCHAR(300)")
    legacy(encoded)
    original = int(sql("SELECT @@GLOBAL.net_write_timeout"))
    try:
        # 仅修改本测试的隔离实例。工具应只延长自己的读会话超时。
        sql("SET GLOBAL net_write_timeout=1")
        subprocess.run([binary.with_name("migrate_users"), "--source", "form"], check=True, timeout=180)
        require(sql("SELECT @@GLOBAL.net_write_timeout") == "1", "迁移改变了全局发送超时")
    finally:
        sql(f"SET GLOBAL net_write_timeout={original}")
    require(sql("SELECT username FROM user ORDER BY username").splitlines() ==
            [n for n, _ in accounts], "大结果集迁移丢失用户")
    require(sql("SELECT username, passwd FROM user_legacy ORDER BY username").splitlines() ==
            [n + "\t" + p for n, p in encoded], "迁移改变了旧表")
    with server(binary, 0, 3) as (_, port):
        for account in (accounts[0], accounts[len(accounts) // 2], accounts[-1]):
            require(post(port, *account) == "welcome", "大结果集迁移后原始输入登录失败")
    sql("DELETE FROM user")
    print("1 秒发送超时下 512 行表单迁移、旧表保留和首中尾登录通过", flush=True)


def check_migration_stream(binary):
    tool = binary.with_name("migrate_users")
    accounts = [(name, secrets.token_hex(12)) for name in ("one", "two", "three")]
    legacy(accounts)
    # 同一会话先预检三行。第二遍返回首行后，分别模拟读取失败、少行和完整发送后超时。
    cases = [
        ("SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='read interrupted'", b"Error reading user_legacy"),
        ("RETURN FALSE", b"Incomplete legacy snapshot"),
        ("SET SESSION wait_timeout=1", None),
    ]
    for action, error in cases:
        sql(f"""
            RENAME TABLE user_legacy TO source_rows;
            DELIMITER //
            CREATE FUNCTION include_row(n VARCHAR(100)) RETURNS BOOLEAN NOT DETERMINISTIC NO SQL
            BEGIN
                SET @seen = COALESCE(@seen, 0) + 1;
                IF @seen >= 5 THEN
                    {action};
                END IF;
                RETURN TRUE;
            END//
            DELIMITER ;
            CREATE VIEW user_legacy AS SELECT * FROM source_rows WHERE include_row(username);
        """)
        try:
            if error:
                expect_failure(tool, error, "--source", "raw")
                require(sql("SELECT COUNT(*) FROM user") == "0", "第二遍读取不完整时未回滚")
            else:
                # 强制覆盖读会话自身的超时。服务器发完小结果集后，写入故意停顿超过 1 秒。
                sql("CREATE TRIGGER slow_writer BEFORE INSERT ON user FOR EACH ROW "
                    "SET @delay=IF(NEW.username='two', SLEEP(1.5), 0)")
                subprocess.run([tool, "--source", "raw"], check=True, timeout=15)
                require(sql("SELECT COUNT(*) FROM user") == "3", "读完后只读连接失效导致写入丢失")
                sql("DELETE FROM user")
        finally:
            sql("DROP TRIGGER IF EXISTS slow_writer; DROP VIEW user_legacy; "
                "DROP FUNCTION include_row; RENAME TABLE source_rows TO user_legacy")
        require(sql("SELECT COUNT(*) FROM user_legacy") == "3", "迁移改变了旧表")
    print("第二遍读取中断、行数不符及读完后超时通过", flush=True)


def check_migration(binary):
    tool = binary.with_name("migrate_users")
    form = ("--source", "form")
    raw = ("--source", "raw")
    expect_failure(tool, b"--source")
    expect_failure(tool, b"--source", "--source", "unknown")

    secret = secrets.token_hex(12)
    # 旧表中的编码长度可以超过 100，限制应用在解码后的字节上。
    sql("ALTER TABLE user_legacy MODIFY username VARCHAR(400)")
    legacy([("a+b", secret), ("a%20b", secret)])
    expect_failure(tool, b"Duplicate", *form)
    require(sql("SELECT COUNT(*) FROM user") == "0", "解码重名时写入了用户")
    for name, password in [("bad%", secret), ("a%00b", secret), ("ok", secret + "%0D"),
                           (quote_plus("测" * 34), secret), ("empty", "")]:
        legacy([(name, password)])
        expect_failure(tool, b"Legacy account", *form)
    require(sql("SELECT COUNT(*) FROM user") == "0", "无效记录未被拒绝")

    # 通过预检后让第二行写入违反目标表唯一约束，验证真实事务回滚。
    legacy([("one", secret), ("two", secret)])
    sql("CREATE TRIGGER duplicate_name BEFORE INSERT ON user FOR EACH ROW SET NEW.username='same'")
    try:
        expect_failure(tool, b"Cannot migrate account", *raw)
    finally:
        sql("DROP TRIGGER duplicate_name")
    require(sql("SELECT COUNT(*) FROM user") == "0", "迁移写入失败未回滚")

    original = ("literal+%20", secret + "+%26")
    legacy([original])
    subprocess.run([tool, *raw], check=True, timeout=15)
    with server(binary, 0, 0) as (_, port):
        require(post(port, *original) == "welcome", "原始值被错误解码")
    sql("DELETE FROM user")

    accounts = [("existing", secret), ("two words", secret), ("测试", secret),
                ("symbols", secret + "+& =%"), ("literal+%20", secret + "%2B+"),
                ("测" * 33 + "x", secret)]
    legacy([(quote_plus(n), quote_plus(p)) for n, p in accounts])
    subprocess.run([tool, *form], check=True, timeout=15)
    expect_failure(tool, b"Migration requires an empty user table", *form)
    require(sql("SELECT COUNT(*) FROM user_legacy") == str(len(accounts)) and
            sql("SELECT COUNT(*) FROM user") == str(len(accounts)), "迁移前后行数不一致")
    sql("GRANT SELECT ON tws_test.user TO 'tws_app'@'localhost';"
        "REVOKE SELECT ON tws_test.* FROM 'tws_app'@'localhost'")
    with server(binary, 1, 3) as (_, port):
        for name, password in accounts:
            require(post(port, name, password) == "welcome", "表单迁移后原始输入无法登录")
        sql("DELETE FROM user WHERE username='existing'")
        require(post(port, "existing", secret) == "logError", "登录仍使用缓存")
    print("旧表两种来源、解码预检、写入回滚、原表保留和迁移后登录通过", flush=True)


def check_registration(binary, work, actor, db_password):
    logdir = work / f"logs-{actor}"
    logdir.mkdir()
    (logdir / "root").symlink_to(ASSETS, target_is_directory=True)
    name = secrets.token_hex(10)
    password = secrets.token_hex(16)
    extra = ("-c", str(1 + actor), "-t", "6", "-l", "0", "-w", str(actor))
    with server(binary, actor, 3, logdir, extra) as (_, port):
        sql("REVOKE INSERT ON tws_test.user FROM 'tws_app'@'localhost'")
        result = post(port, name, password, True)
        require(result == 500, f"写入失败未返回 500，得到 {result}")
        require(post(port, name, password) == "logError", "写入失败后账户可登录")
        sql("GRANT INSERT ON tws_test.user TO 'tws_app'@'localhost'")
        clients = 12
        barrier = threading.Barrier(clients)
        with ThreadPoolExecutor(max_workers=clients) as pool:
            results = list(pool.map(lambda _: post(port, name, password, True, barrier), range(clients)))
        require(results.count("log") == 1 and results.count("registerError") == clients - 1,
                "同名并发注册结果异常")
        require(post(port, name, password) == "welcome", "注册成功后登录失败")
        require(post(port, name + "b", password, True) == "log", "第二次不同名注册失败")
        hashes = sql(f"SELECT password_hash FROM user WHERE username IN ('{name}', '{name}b')").splitlines()
        require(len(set(hashes)) == 2 and all(h.startswith("$argon2id$") and password not in h
                                             for h in hashes), "应分别保存加盐的 Argon2id 哈希")
    logs = b"".join(path.read_bytes() for path in logdir.glob("*ServerLog*"))
    require(b"operation=register result=error" in logs, "未记录写入失败")
    require(all(secret.encode() not in logs for secret in (name, password, db_password, *hashes,
                                                            "INSERT INTO", "password=")), "日志有敏感信息")
    print(f"actor={actor} 写入失败、12 路同名注册、独立盐和日志脱敏通过", flush=True)


def check_account_shutdown(binary, actor):
    name, password = secrets.token_hex(8), secrets.token_hex(16)
    # 命名锁标记 INSERT 已执行到触发器。唯一的数据库租约仍由注册请求持有。
    sql("CREATE TRIGGER hold_insert BEFORE INSERT ON user FOR EACH ROW "
        "DO SLEEP(IF(GET_LOCK('tws_inserting', 0), 0.7, 0))")
    try:
        with server(binary, actor, 3, extra_args=("-c", "1", "-t", "3")) as (proc, port), \
                ThreadPoolExecutor(max_workers=1) as pool:
            registration = pool.submit(post, port, name, password, True)
            deadline = time.monotonic() + 5
            while sql("SELECT IS_USED_LOCK('tws_inserting') IS NOT NULL") != "1":
                require(not registration.done() and time.monotonic() < deadline, "未观察到在途写入")
                time.sleep(.01)
            login = http.client.HTTPConnection(HOST, port, timeout=5)
            try:
                login.request("POST", "/2CGISQL.cgi", urlencode({"user": name, "password": password}),
                              {"Content-Type": "application/x-www-form-urlencoded"})
                # 后续静态请求已处理，登录在等连接，插入尚未完成。
                get_page(port, "/", wait_close=True)
                require(not registration.done(), "未在注册期间触发停机")
                proc.terminate()
                require(registration.result(timeout=5) == "log", "停机时注册响应缺失")
                reply = login.getresponse()
                require(reply.status == 200 and reply.getheader("Connection") == "close" and
                        reply.read() == (ASSETS / "welcome.html").read_bytes(),
                        "停机时等待租约的登录未完成")
                require(proc.wait(timeout=5) == 0, "注册排空后未正常退出")
            finally:
                login.close()
        require(sql(f"SELECT COUNT(*) FROM user WHERE username='{name}'") == "1", "注册写入结果异常")
    finally:
        sql("DROP TRIGGER hold_insert")
    print(f"actor={actor} SIGTERM 在途注册、等待借用、响应及落库通过", flush=True)


def check_slow_registrations(binary, actor, stopping):
    # 单个工作线程串行处理。一条 SQL 的耗时小于客户端超时，整批超过排队或停机期限。
    count = 3 if stopping else 9
    prefix = secrets.token_hex(10)
    sql("CREATE TRIGGER slow_insert BEFORE INSERT ON user FOR EACH ROW "
        "DO SLEEP(IF(GET_LOCK('tws_slow_insert', 0), 2, 0))")
    try:
        with server(binary, actor, 3, extra_args=("-c", "1", "-t", "1")) as (proc, port), \
                ExitStack() as stack:
            baseline = fd_count(proc)
            clients = {}
            for i in range(count):
                name = prefix + str(i)
                clients[name] = stack.enter_context(socket.create_connection((HOST, port), timeout=22))
            for name, client in clients.items():
                body = urlencode({"user": name, "password": secrets.token_hex(12)}).encode()
                client.sendall(b"POST /3CGISQL.cgi HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n"
                               b"Content-Type: application/x-www-form-urlencoded\r\n"
                               b"Content-Length: " + str(len(body)).encode() + b"\r\n\r\n" + body)
            if stopping:
                deadline = time.monotonic() + 5
                while sql("SELECT IS_USED_LOCK('tws_slow_insert') IS NOT NULL") != "1":
                    require(time.monotonic() < deadline, "未观察到慢注册")
                    time.sleep(.01)
                proc.terminate()
                stopped_at = time.monotonic()

            succeeded = set()
            for name, client in clients.items():
                with http.client.HTTPResponse(client) as reply:
                    try:
                        reply.begin()
                    except (http.client.RemoteDisconnected, ConnectionResetError):
                        continue
                    require(reply.status == 200 and reply.read() == (ASSETS / "log.html").read_bytes(),
                            "慢注册响应异常")
                    succeeded.add(name)
            if stopping:
                # 第三条 SQL 尚在执行，网络已到排空期限，主线程在等待工作线程退出。
                require(4.5 <= time.monotonic() - stopped_at < 6.5 and proc.poll() is None,
                        "未在排空到期后等到在途 SQL")
                proc.send_signal(signal.SIGINT)
                require(proc.wait(timeout=5) == 0, "等待工作线程时重复信号改变了退出码")
            else:
                # 同一线程已经处理完前面的任务，此时核对数据库不会漏掉晚执行的写入。
                get_page(port, "/", wait_close=True)
                require(fd_count(proc) == baseline, "任务超时后未回收全部连接")

        rows = set(sql(f"SELECT username FROM user WHERE username LIKE '{prefix}%'").splitlines())
        if stopping:
            require(len(succeeded) == 2 and rows == set(clients), "排空前后的响应或在途写入结果异常")
        else:
            require(0 < len(succeeded) < count and rows == succeeded,
                    f"排队超时后仍写入或丢失在途响应，成功页 {len(succeeded)}，落库 {len(rows)}")
    finally:
        sql("DROP TRIGGER slow_insert")
    print(f"actor={actor} 慢注册 stopping={stopping} 成功页={len(succeeded)} 落库={len(rows)} 通过",
          flush=True)


def check_queue_write(binary, stopping):
    # 单个工作线程、一个排队位置。先让视频进入等待可写，再用慢注册占住工作线程。
    sql("CREATE TRIGGER hold_insert BEFORE INSERT ON user FOR EACH ROW "
        "DO SLEEP(IF(GET_LOCK('tws_inserting', 0), 1, 0))")
    try:
        with server(binary.parent / "examples/small_queue", 1, 3,
                    extra_args=("-t", "1", "-c", "1", "-r", str(ASSETS))) as (proc, port), \
                ThreadPoolExecutor(max_workers=1) as pool, ExitStack() as stack:
            def connect():
                return stack.enter_context(socket.create_connection((HOST, port), timeout=6))

            idle = connect()
            video = connect()
            video.sendall(b"GET /xxx.mp4 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
            stream = stack.enter_context(video.makefile("rb"))
            require(stream.readline() == b"HTTP/1.1 200 OK\r\n", "视频未开始传输")
            path = ASSETS / "xxx.mp4"
            require(int(http.client.parse_headers(stream)["Content-Length"]) == path.stat().st_size,
                    "视频长度异常")

            registration = pool.submit(post, port, secrets.token_hex(8), secrets.token_hex(16), True)
            deadline = time.monotonic() + 5
            while sql("SELECT IS_USED_LOCK('tws_inserting') IS NOT NULL") != "1":
                require(not registration.done() and time.monotonic() < deadline, "未观察到慢注册")
                time.sleep(.01)

            # 两个首页请求中一个排队，另一个立即收到 503，不假设 epoll 的投递顺序。
            homes = [connect(), connect()]
            for sock in homes:
                sock.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
            ready, _, _ = select.select(homes, [], [], 3)
            require(len(ready) == 1, "未观察到队满拒绝")
            with http.client.HTTPResponse(ready[0]) as busy:
                busy.begin()
                require(busy.status == 503 and not busy.read(), "新任务未返回 503")
            homes.remove(ready[0])
            if stopping:
                proc.terminate()
                require(not idle.recv(1), "未开始停机排空")
            require(not registration.done(), "续写前工作线程已空闲")
            with path.open("rb") as src:
                while chunk := src.read(65536):
                    require(stream.read(len(chunk)) == chunk, "Reactor 队满时视频被截断")
            require(not stream.read(1), "视频响应后存在额外数据")
            require(registration.result(timeout=5) == "log", "慢注册响应异常")
            with http.client.HTTPResponse(homes[0]) as queued:
                queued.begin()
                require(queued.status == 200 and queued.read() == (ASSETS / "judge.html").read_bytes(),
                        "已排队的首页请求未完成")
    finally:
        sql("DROP TRIGGER hold_insert")
    print(f"Reactor 队满 stopping={stopping} 新任务拒绝、续写及排队请求通过", flush=True)


def check_log_shutdown(binary, work, actor, async_log):
    logdir = work / f"concurrent-logs-{actor}-{async_log}"
    logdir.mkdir()
    (logdir / "root").symlink_to(ASSETS, target_is_directory=True)
    clients, rounds = 16, 16
    barrier = threading.Barrier(clients)
    name, password = secrets.token_hex(10), secrets.token_hex(16)
    extra = ("-l", "0", "-w", str(async_log))
    with server(binary, actor, 3, logdir, extra) as (_, port):
        # 仅在隔离实例中暂时撤销读表权限，每次请求应产生一条可核对的错误日志。
        sql("REVOKE SELECT ON tws_test.user FROM 'tws_app'@'localhost'")
        try:
            def client(_):
                for n in range(rounds):
                    result = post(port, name, password, barrier=barrier if n == 0 else None)
                    require(result == 500, "未产生预期的数据库查询失败")

            with ThreadPoolExecutor(max_workers=clients) as pool:
                list(pool.map(client, range(clients)))
        finally:
            sql("GRANT SELECT ON tws_test.user TO 'tws_app'@'localhost'")

    # server 上下文已发送 SIGTERM 并等待退出。此处不再轮询或补充刷新。
    logs = b"".join(path.read_bytes() for path in logdir.glob("*ServerLog*"))
    lines = logs.splitlines(keepends=True)
    require(len(lines) == clients * rounds and
            all(line.endswith(b"[error]: Account operation=login result=error\n") for line in lines),
            f"停机后日志条数或内容异常，共 {len(lines)} 条")
    require(name.encode() not in logs and password.encode() not in logs, "并发日志包含凭据")
    print(f"actor={actor} 异步日志={async_log} 并发={clients} SIGTERM 后核对 {len(lines)} 条日志通过",
          flush=True)


def check_file_size_limit(binary, work, async_log):
    # 限制只施加在本次服务子进程，保留可写的备用输出。
    logdir = work / f"size-limit-{async_log}"
    logdir.mkdir()
    path = logdir / time.strftime("%Y_%m_%d_ServerLog")
    limit = 1024 * 1024
    original = b"x" * (limit - 38) + b"\n"
    path.write_bytes(original)
    with tempfile.TemporaryFile() as errors:
        with server(binary, 0, 3, logdir, ("-l", "0", "-w", str(async_log)), stderr=errors) as (proc, port):
            resource.prlimit(proc.pid, resource.RLIMIT_CORE, (0, 0))
            resource.prlimit(proc.pid, resource.RLIMIT_FSIZE, (limit, limit))
            sql("REVOKE SELECT ON tws_test.user FROM 'tws_app'@'localhost'")
            try:
                for _ in range(2):
                    require(post(port, secrets.token_hex(8), secrets.token_hex()) == 500,
                            "未触发文件大小限制下的错误日志")
            finally:
                sql("GRANT SELECT ON tws_test.user TO 'tws_app'@'localhost'")
            get_page(port, "/", wait_close=True)
        errors.seek(0)
        replay = errors.read().decode("utf-8")
    require(path.read_bytes() == original, "文件超限后没有精确撤销残行")
    marker = "Account operation=login result=error\n"
    require(replay.count(marker) == 1 and f"errno={errno.EFBIG}" in replay,
            "文件超限时未向标准错误流完整重放")
    next_volume = Path(str(path) + ".1").read_text()
    require(next_volume.count("\n") == 1 and next_volume.endswith(marker), "文件超限后未换卷恢复")
    print(f"异步日志={async_log} 文件超限后存活、回退、重放和换卷通过", flush=True)


def check_signal_during_log_drain(binary, work):
    # 用填满的 FIFO 暂停异步写线程，确保第二个停止信号落在工作线程退出之后。
    logdir = work / "signal-logs"
    logdir.mkdir()
    path = logdir / time.strftime("%Y_%m_%d_ServerLog")
    os.mkfifo(path)
    with ExitStack() as stack:
        fifo = os.open(path, os.O_RDWR | os.O_NONBLOCK)
        stack.callback(os.close, fifo)
        size = fcntl.fcntl(fifo, fcntl.F_GETPIPE_SZ)
        require(os.write(fifo, b"x" * size) == size, "无法暂停日志写入")
        extra = ("-t", "2", "-l", "0", "-w", "1")
        with server(binary, 0, 3, logdir, extra) as (proc, port):
            try:
                sql("REVOKE SELECT ON tws_test.user FROM 'tws_app'@'localhost'")
                try:
                    require(post(port, secrets.token_hex(8), secrets.token_hex()) == 500,
                            "未触发异步错误日志")
                finally:
                    sql("GRANT SELECT ON tws_test.user TO 'tws_app'@'localhost'")
                tasks = Path(f"/proc/{proc.pid}/task")
                before = len(list(tasks.iterdir()))
                proc.terminate()
                deadline = time.monotonic() + 3
                while len(list(tasks.iterdir())) > before - 2:
                    require(proc.poll() is None and time.monotonic() < deadline, "未进入日志排空阶段")
                    time.sleep(.01)
                proc.terminate()
            finally:
                os.read(fifo, size)
            require(proc.wait(timeout=5) == 0, "日志排空时重复信号改变了退出码")
            require(os.read(fifo, 4096).endswith(b"Account operation=login result=error\n"),
                    "重复停机信号导致异步日志丢失")
    print("异步日志排空期间重复 SIGTERM 和记录核对通过", flush=True)


def check_accept_retry(binary, work, actor, mode, async_log):
    # 仅降低测试子进程的软限制，制造临时 EMFILE，恢复时不再发第二个连接。
    logdir = work / f"listener-{actor}-{mode}-{async_log}"
    logdir.mkdir()
    extra = ("-t", "1", "-l", "0", "-w", str(async_log))
    with server(binary, actor, mode, logdir, extra) as (proc, port):
        limits = resource.prlimit(proc.pid, resource.RLIMIT_NOFILE)
        resource.prlimit(proc.pid, resource.RLIMIT_NOFILE, (3, limits[1]))
        with socket.create_connection((HOST, port), timeout=3) as pending:
            pending.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
            try:
                deadline = time.monotonic() + 2
                while True:
                    logs = "".join(path.read_text() for path in logdir.glob("*ServerLog*"))
                    # 上报线程可能合并多次重试，累计数可以跳过 3。
                    counts = re.findall(r"total=(\d+) ", logs)
                    if counts and int(counts[-1]) >= 3:
                        break
                    require(time.monotonic() < deadline, "未观察到接入失败退避")
                    time.sleep(.01)
            finally:
                resource.prlimit(proc.pid, resource.RLIMIT_NOFILE, limits)
            with http.client.HTTPResponse(pending) as reply:
                reply.begin()
                require(reply.status == 200 and reply.read() == (ASSETS / "judge.html").read_bytes(),
                        "监听恢复后首页响应异常")
    logs = "".join(path.read_text() for path in sorted(logdir.glob("*ServerLog*")))
    reported = 0
    for code, delay, count, total in re.findall(
            r"Listener error (\d+), retry in (\d+) ms, count=(\d+) total=(\d+) ", logs):
        reported += int(count)
        require(int(total) == reported and int(count) > 0, "监听失败合并计数错误")
        expected = min(10 * 2 ** min(reported - 1, 5), 250)
        require(int(code) == errno.EMFILE and int(delay) == expected, "错误码或退避时间错误")
    require(reported >= 3, "接入重试日志不完整")
    print(f"actor={actor} mode={mode} 接入失败退避、重挂和单连接恢复通过", flush=True)


def check_pool(binary):
    # 单独使用环境变量传递测试口令，确认文件和环境变量同时存在时启动失败。
    env = dict(os.environ, TWS_DB_PASSWORD=Path(os.environ["TWS_DB_PASSWORD_FILE"]).read_text().strip())
    expect_failure(binary, b"TWS_DB_PASSWORD_FILE", env=env)
    previous = os.environ.pop("TWS_DB_PASSWORD_FILE")
    os.environ["TWS_DB_PASSWORD"] = env["TWS_DB_PASSWORD"]
    try:
        with server(binary, 1, 3, extra_args=("-c", "2")) as (_, port):
            sessions = "SELECT ID FROM information_schema.processlist WHERE USER='tws_app' ORDER BY ID"
            ids = sql(sessions).splitlines()
            require(len(ids) == 2, "连接池初始容量错误")
            # 保留一个健康会话，被回收的连接在并发借用时再补齐。
            sql(f"KILL CONNECTION {int(ids[1])}")
            require(post(port, "unknown", secrets.token_hex()) == "logError", "未使用健康连接")
            require(sql(sessions) == ids[0], "仍有空闲连接却重建了失效会话")
            sql("CREATE TRIGGER pool_delay BEFORE INSERT ON user FOR EACH ROW "
                "DO SLEEP(IF(GET_LOCK('tws_pool', 0), 0.8, 0))")
            try:
                with ThreadPoolExecutor(max_workers=1) as pool:
                    write = pool.submit(post, port, secrets.token_hex(10), secrets.token_hex(), True)
                    deadline = time.monotonic() + 4
                    while sql("SELECT IS_USED_LOCK('tws_pool') IS NOT NULL") != "1":
                        require(not write.done() and time.monotonic() < deadline, "未观察到在途注册")
                        time.sleep(.01)
                    require(post(port, "unknown", secrets.token_hex()) == "logError", "未恢复池容量")
                    require(not write.done(), "登录一直等到注册归还了连接")
                    require(write.result(timeout=5) == "log", "注册写入失败")
                    # 触发器执行期间会话可能显示为定义者，待 SQL 完成再按应用用户统计。
                    restored = sql(sessions).splitlines()
                    require(len(restored) == 2 and ids[0] in restored, "连接池未补齐缺口")
            finally:
                sql("DROP TRIGGER pool_delay")
                sql("DELETE FROM user")
    finally:
        os.environ.pop("TWS_DB_PASSWORD")
        os.environ["TWS_DB_PASSWORD_FILE"] = previous
    print("凭据来源、部分连接失效、健康连接复用和池容量恢复通过", flush=True)


def check_null_hash(binary, actor):
    # 启动校验后才变更表结构，确认异常结果行不会中止唯一的工作线程。
    good, bad = secrets.token_hex(10), secrets.token_hex(10)
    password = secrets.token_hex(16)
    sessions = "SELECT ID FROM information_schema.processlist WHERE USER='tws_app'"
    with server(binary, actor, 3, extra_args=("-c", "1", "-t", "1")) as (_, port):
        initial = sql(sessions)
        require(initial.isdigit(), "未找到唯一的应用会话")
        require(post(port, good, password, True) == "log", "异常行测试准备失败")
        sql("ALTER TABLE user MODIFY password_hash VARCHAR(255) CHARACTER SET ascii NULL")
        try:
            sql(f"INSERT INTO user (username, password_hash) VALUES ('{bad}', NULL)")
            require(post(port, bad, password) == 500, "NULL 哈希未返回 500")
            get_page(port, "/", wait_close=True)
            require(post(port, good, password) == "welcome", "异常行影响了正常账户登录")
            require(post(port, good, password, True) == "registerError", "重复键未返回重名页")
            require(sql(sessions) == initial, "结果行转换失败或重复键不应丢弃健康连接")
        finally:
            sql(f"DELETE FROM user WHERE username IN ('{good}', '{bad}');"
                "ALTER TABLE user MODIFY password_hash VARCHAR(255) CHARACTER SET ascii NOT NULL")
    print(f"actor={actor} 异常哈希、工作线程存活及健康连接复用通过", flush=True)


def check_sql_timeout(binary, actor):
    good, slow = secrets.token_hex(10), secrets.token_hex(10)
    password = secrets.token_hex(16)
    sessions = "SELECT ID FROM information_schema.processlist WHERE USER='tws_app'"
    # 在预热前创建触发器，避免 DDL 触发服务器重新准备缓存中的 INSERT，
    # 干扰隔离实例的语句执行计数。只有第二次注册超过 3 秒读超时。
    sql("CREATE TRIGGER delayed_reply BEFORE INSERT ON user FOR EACH ROW "
        f"DO SLEEP(IF(NEW.username='{slow}', 4, 0))")
    try:
        with server(binary, actor, 3, extra_args=("-c", "1", "-t", "1")) as (_, port):
            require(post(port, good, password, True) == "log", "超时测试注册失败")
            require(post(port, good, password) == "welcome", "超时测试登录失败")
            initial = sql(sessions)
            require(initial.isdigit(), "未找到唯一的应用会话")
            before = int(sql("SHOW GLOBAL STATUS LIKE 'Com_insert'").split()[1])
            require(post(port, slow, password, True) == 500, "SQL 读超时未返回 500")
            # 等待 INSERT 完成，将后续登录与仍在执行的事务隔开。
            sql("DROP TRIGGER delayed_reply")
            after = int(sql("SHOW GLOBAL STATUS LIKE 'Com_insert'").split()[1])
            require(after - before == 1, f"超时注册期望执行一次，实际 {after - before} 次")
            require(post(port, good, password) == "welcome", "迟到的注册应答影响了后续登录")
            restored = sql(sessions)
            require(restored.isdigit() and restored != initial, "超时连接未被替换")
    finally:
        sql("DROP TRIGGER IF EXISTS delayed_reply;"
            f"DELETE FROM user WHERE username IN ('{good}', '{slow}')")
    print(f"actor={actor} SQL 读超时、写入不重放及登录恢复通过", flush=True)


def check_peer(binary, peer):
    for first, second in ((binary, peer), (peer, binary)):
        name = "测试 +%&" + secrets.token_hex(8)
        password = secrets.token_hex(17) + "+% 空格"
        with server(first, 0, 0) as (_, port):
            require(post(port, name, password, True) == "log", "跨版本注册未成功")
        with server(second, 1, 3) as (_, port):
            require(post(port, name, password) == "welcome", "跨版本登录未成功")
            require(post(port, name, password, True) == "registerError", "跨版本重名页错误")
            require(post(port, name, password + "x") == "logError", "跨版本错误密码页异常")
        print(f"{first.name} 注册，{second.name} 登录、重名及错误密码通过", flush=True)


def check_recovery(binary, work, db):
    name, password = secrets.token_hex(8), secrets.token_hex()
    with server(binary, 1, 3, extra_args=("-c", "1")) as (_, port):
        require(post(port, name, password, True) == "log", "断线测试准备失败")
        db.terminate()
        require(db.wait(timeout=20) == 0, "临时 MySQL 未正常退出")
        get_page(port, "/")
        require(post(port, name, password) == 503, "数据库离线时账户请求未返回 503")
        with mysql_instance(work):
            require(post(port, name, password) == "welcome", "数据库重启后连接未恢复")
    print("数据库离线期间静态首页、账户 503 和重连恢复通过", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--full", action="store_true", help="同时执行 HTTP 和并发回归测试")
    parser.add_argument("--peer", type=Path, help="可选的另一个版本的可执行文件，核对账户互通")
    args = parser.parse_args()
    binary = args.binary.resolve()
    os.environ.pop("MYSQL_PWD", None)
    os.environ.pop("TWS_DB_PASSWORD", None)
    if args.full and not (binary.parent / "examples/small_queue").is_file():
        parser.error("请先用 cargo build --locked --bins --examples 构建同一配置的测试示例")
    with tempfile.TemporaryDirectory(prefix="tws-db-") as temp:
        work = Path(temp)
        db_password = secrets.token_hex(24)
        secret = work / "app.secret"
        secret.write_text(db_password + "\n")
        secret.chmod(0o600)
        os.environ.update(TWS_DB_USER="tws_app", TWS_DB_NAME="tws_test", TWS_DB_PASSWORD_FILE=str(secret))
        with mysql_instance(work) as db:
            check_startup(binary, work, db_password)
            check_pool(binary)
            check_migration_charset(binary)
            check_migration_timeout(binary)
            check_migration_stream(binary)
            if args.full:
                check_migration_backpressure(binary)
            check_migration(binary)
            for actor in (0, 1):
                for mode in range(4):
                    check_accept_retry(binary, work, actor, mode, mode % 2)
                check_registration(binary, work, actor, db_password)
                check_account_shutdown(binary, actor)
                if args.full:
                    check_null_hash(binary, actor)
                    check_sql_timeout(binary, actor)
                    check_slow_registrations(binary, actor, stopping=False)
                    check_slow_registrations(binary, actor, stopping=True)
                for async_log in (0, 1):
                    check_log_shutdown(binary, work, actor, async_log)
            if args.full:
                for stopping in (False, True):
                    check_queue_write(binary, stopping)
                for async_log in (0, 1):
                    check_file_size_limit(binary, work, async_log)
                check_signal_during_log_drain(binary, work)
                for script, flag in (("http_integration.py", "--accounts"), ("concurrency.py", "--timeouts")):
                    subprocess.run([sys.executable, "-B", TESTS / script, binary, flag], check=True, timeout=180)
            if args.peer:
                check_peer(binary, args.peer.resolve(strict=True))
            check_recovery(binary, work, db)


if __name__ == "__main__":
    main()
