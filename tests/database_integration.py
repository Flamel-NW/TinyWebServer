"""创建仅监听临时 Unix 套接字的 MySQL 8 实例，测试结束后删除测试数据。"""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import http.client
import os
from pathlib import Path
import secrets
import subprocess
import sys
import tempfile
import threading
import time
from urllib.parse import urlencode

from concurrency import HOST, ROOT, get_page, server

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


def check_migration(binary):
    tool = binary.with_name("migrate_users")
    password = secrets.token_hex()
    sql(f"INSERT INTO user_legacy VALUES ('existing','{password}'),('existing','{password}')")
    expect_failure(tool, b"Cannot migrate account")
    require(sql("SELECT COUNT(*) FROM user") == "0", "迁移失败未回滚")
    sql("DELETE FROM user_legacy LIMIT 1")
    subprocess.run([tool], check=True, timeout=15)
    expect_failure(tool, b"Migration requires an empty user table")
    require(sql("SELECT COUNT(*) FROM user_legacy") == "1", "迁移改动了源表")
    sql("GRANT SELECT ON tws_test.user TO 'tws_app'@'localhost';"
        "REVOKE SELECT ON tws_test.* FROM 'tws_app'@'localhost'")
    with server(binary, 1, 3) as (_, port):
        require(post(port, "existing", password) == "welcome", "迁移后无法登录")
        sql("DELETE FROM user WHERE username='existing'")
        require(post(port, "existing", password) == "logError", "登录仍使用缓存")
    print("迁移失败回滚、原表保留、迁移后登录和运行时变更通过", flush=True)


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
    args = parser.parse_args()
    binary = args.binary.resolve()
    os.environ.pop("MYSQL_PWD", None)
    os.environ.pop("TWS_DB_PASSWORD", None)
    with tempfile.TemporaryDirectory(prefix="tws-db-") as temp:
        work = Path(temp)
        db_password = secrets.token_hex(24)
        secret = work / "app.secret"
        secret.write_text(db_password + "\n")
        secret.chmod(0o600)
        os.environ.update(TWS_DB_USER="tws_app", TWS_DB_NAME="tws_test", TWS_DB_PASSWORD_FILE=str(secret))
        with mysql_instance(work) as db:
            check_startup(binary, work, db_password)
            env = dict(os.environ, TWS_DB_PASSWORD=db_password)
            del env["TWS_DB_PASSWORD_FILE"]
            subprocess.run([binary.with_name("db_pool_test")], env=env, check=True, timeout=15)
            check_migration(binary)
            for actor in (0, 1):
                check_registration(binary, work, actor, db_password)
                for async_log in (0, 1):
                    check_log_shutdown(binary, work, actor, async_log)
            if args.full:
                for script, flag in (("http_integration.py", "--accounts"), ("concurrency.py", "--timeouts")):
                    subprocess.run([sys.executable, "-B", TESTS / script, binary, flag], check=True, timeout=180)
            check_recovery(binary, work, db)


if __name__ == "__main__":
    main()
