"""真实 HTTP/1.1 联调。仅 --accounts 会往测试库写入一个随机测试账户。"""

import argparse
from contextlib import closing
import http.client
import os
from pathlib import Path
import secrets
import signal
import socket
import subprocess
import tempfile
import time
from urllib.parse import urlencode

from concurrency import HOST, ROOT, server

ASSETS = ROOT / "root"


def check_page(conn, path, expected, body=None, headers=None):
    conn.request("GET" if body is None else "POST", path, body, headers or {})
    reply = conn.getresponse()
    data = (ASSETS / expected).read_bytes()
    if (reply.status != 200 or reply.length != len(data) or reply.read() != data
            or reply.headers.get_content_type() != "text/html"):
        raise RuntimeError(f"{path} 响应与 {expected} 不匹配")


def check_keep_alive(port):
    conn = http.client.HTTPConnection(HOST, port, timeout=5)
    try:
        conn.connect()
        sock = conn.sock
        check_page(conn, "/?from=test", "judge.html", headers={"Connection": "keep-alive"})
        check_page(conn, "/log.html", "log.html")
        for path in ("/missing.html", "/5-other"):
            conn.request("GET", path)
            reply = conn.getresponse()
            length = reply.length
            if reply.status != 404 or not length or len(reply.read()) != length:
                raise RuntimeError("404 状态码或长度错误")
        for path, page in (("/0", "register.html"), ("/1", "log.html"), ("/5", "picture.html"),
                           ("/6", "video.html"), ("/7", "fans.html")):
            check_page(conn, path, page, body=b"")
        if conn.sock is not sock:
            raise RuntimeError("未复用同一连接")
    finally:
        conn.close()


def check_pipeline(port):
    with socket.create_connection((HOST, port), timeout=5) as sock, sock.makefile("rb") as stream:
        sock.sendall(b"POST /5 HTTP/1.1\r\nHost: localhost\r\nContent-Length: 10\r\n\r\nview=photo"
                     b"GET /judge.html HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
        for page in ("picture.html", "judge.html"):
            if stream.readline() != b"HTTP/1.1 200 OK\r\n":
                raise RuntimeError("连续请求的响应顺序错误")
            headers = http.client.parse_headers(stream)
            length = int(headers["Content-Length"])
            if stream.read(length) != (ASSETS / page).read_bytes():
                raise RuntimeError("连续请求的响应边界错误")
        if stream.read(1):
            raise RuntimeError("要求关闭后多出响应数据")


def check_half_close(port):
    for request, status in (
        (b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n", 200),
        (b"GET / HTTP/1.1\r\nMissing-colon\r\n\r\n", 400),
        (b"POST /5 HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n\r\nab", 400),
    ):
        with socket.create_connection((HOST, port), timeout=5) as sock:
            sock.sendall(request)
            sock.shutdown(socket.SHUT_WR)
            reply = http.client.HTTPResponse(sock)
            reply.begin()
            length = reply.length
            data = reply.read()
            if reply.status != status or length != len(data) or sock.recv(1):
                raise RuntimeError("读半关闭后响应或连接状态错误")
            if status == 200 and data != (ASSETS / "judge.html").read_bytes():
                raise RuntimeError("读半关闭导致响应不完整")


def check_download(port, filename, mime):
    conn = http.client.HTTPConnection(HOST, port, timeout=10)
    try:
        conn.request("GET", "/" + filename)
        reply = conn.getresponse()
        path = ASSETS / filename
        if (reply.status != 200 or reply.length != path.stat().st_size
                or reply.headers.get_content_type() != mime):
            raise RuntimeError(f"{filename} 响应头错误")
        # 先暂停接收，让大文件发送进入等待可写的分支。
        time.sleep(0.03)
        with path.open("rb") as src:
            while chunk := src.read(65536):
                if reply.read(len(chunk)) != chunk:
                    raise RuntimeError(f"{filename} 传输内容不一致")
        check_page(conn, "/", "judge.html")
    finally:
        conn.close()


def check_download_shutdown(binary, actor, stalled):
    with server(binary, actor, 3) as (proc, port), \
            socket.create_connection((HOST, port), timeout=8) as sock, sock.makefile("rb") as stream, \
            closing(http.client.HTTPConnection(HOST, port, timeout=3)) as idle:
        check_page(idle, "/", "judge.html")
        # 只读取响应头，留足够大的正文迫使服务器等待 EPOLLOUT。
        sock.sendall(b"GET /xxx.mp4 HTTP/1.1\r\nHost: localhost\r\n\r\n"
                     b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n")
        if stream.readline() != b"HTTP/1.1 200 OK\r\n":
            raise RuntimeError("停机下载响应头异常")
        length = int(http.client.parse_headers(stream)["Content-Length"])
        path = ASSETS / "xxx.mp4"
        if length != path.stat().st_size:
            raise RuntimeError("停机下载长度异常")
        start = time.monotonic()
        proc.send_signal(signal.SIGINT if stalled else signal.SIGTERM)
        if idle.sock is None or idle.sock.recv(1):
            raise RuntimeError("停机未关闭空闲连接")
        if stalled:
            if proc.wait(timeout=8) != 0 or not 4.5 <= time.monotonic() - start <= 8:
                raise RuntimeError("未按排空期限停止慢读连接")
        else:
            with path.open("rb") as src:
                while chunk := src.read(65536):
                    if stream.read(len(chunk)) != chunk:
                        raise RuntimeError("停机丢失尚未写完的正文")
            if stream.read(1) or proc.wait(timeout=3) != 0:
                raise RuntimeError("停机后仍派发流水线请求或未及时退出")
    print(f"actor={actor} 停机下载 stalled={stalled} 通过", flush=True)


def check_file_status(binary):
    with tempfile.TemporaryDirectory() as work:
        root = Path(work) / "root"
        root.mkdir()
        (root / "judge.html").write_bytes((ASSETS / "judge.html").read_bytes())
        (root / "empty.txt").touch(mode=0o644)
        (root / "private.txt").touch(mode=0o600)
        for name in ("judge.html", "empty.txt"):
            (root / name).chmod(0o644)
        nested = root / "nested"
        nested.mkdir()
        for size in (4095, 4096, 4097):
            path = nested / f"{size}.txt"
            path.write_bytes(b"x" * size)
            path.chmod(0o644)
        with server(binary, 0, 0, work, ("-r", "root")) as (_, port):
            conn = http.client.HTTPConnection(HOST, port, timeout=5)
            try:
                for size in (4095, 4096, 4097):
                    conn.request("GET", f"/nested/{size}.txt")
                    reply = conn.getresponse()
                    if reply.status != 200 or reply.length != size or reply.read() != b"x" * size:
                        raise RuntimeError(f"{size} 字节文件响应不完整")
                conn.request("GET", "/private.txt")
                reply = conn.getresponse()
                if reply.status != 403 or not reply.read():
                    raise RuntimeError("无读取权限的文件未返回 403")
                conn.request("GET", "/empty.txt")
                reply = conn.getresponse()
                if reply.status != 200 or reply.length != 0 or reply.read():
                    raise RuntimeError("空文件应返回零字节正文")
                check_page(conn, "/", "judge.html")
            finally:
                conn.close()


def check_accounts(binary):
    name = "测试 " + secrets.token_hex(5)
    password = secrets.token_hex(8) + "+&='"
    form = {"Content-Type": "application/x-www-form-urlencoded; charset=UTF-8"}
    with server(binary, 0, 0) as (_, port):
        conn = http.client.HTTPConnection(HOST, port, timeout=5)
        try:
            check_page(conn, "/3CGISQL.cgi", "log.html",
                       urlencode({"password": password, "user": name}), form)
        finally:
            conn.close()
    with server(binary, 1, 3) as (_, port):
        conn = http.client.HTTPConnection(HOST, port, timeout=5)
        try:
            # 登录时改变字段顺序及空格的编码，验证数据库中的值已经解码。
            body = urlencode({"user": name, "password": password}).replace("+", "%20")
            check_page(conn, "/2CGISQL.cgi", "welcome.html", body, form)
            check_page(conn, "/3CGISQL.cgi", "registerError.html", body, form)
            check_page(conn, "/2CGISQL.cgi", "logError.html", body + "x", form)
        finally:
            conn.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--accounts", action="store_true", help="在测试库注册一个临时用户并重启验证")
    args = parser.parse_args()
    if not Path(os.environ.get("MYSQL_UNIX_PORT", "")).is_socket():
        parser.error("请用 MYSQL_UNIX_PORT 指定本地测试库套接字")
    binary = args.binary.resolve()
    for bad in ("4", "-1", "1x"):
        result = subprocess.run([binary, "-m", bad], capture_output=True, timeout=5)
        if result.returncode != 1 or b"-m" not in result.stderr:
            raise RuntimeError("非法触发模式未被拒绝")
    for actor in (0, 1):
        for mode in range(4):
            with server(binary, actor, mode) as (_, port):
                check_keep_alive(port)
                check_pipeline(port)
                check_half_close(port)
                check_download(port, "xxx.jpg", "image/jpeg")
                check_download(port, "xxx.mp4", "video/mp4")
            print(f"actor={actor} mode={mode} 长连接、连续请求、半关闭和完整下载通过", flush=True)
        check_download_shutdown(binary, actor, False)
        check_download_shutdown(binary, actor, True)
    with tempfile.TemporaryDirectory() as empty:
        # 工作目录没有 root/，默认资源应随二进制一起部署。
        with server(binary, 1, 3, empty) as (_, port):
            check_keep_alive(port)
        result = subprocess.run([binary, "-r", "missing"], cwd=empty, capture_output=True, timeout=5)
        if result.returncode != 1 or b"missing" not in result.stderr:
            raise RuntimeError("无效资源目录未被拒绝")
    check_file_status(binary)
    print("独立目录启动、-r、嵌套目录、4096 字节边界、403、空文件通过", flush=True)
    if args.accounts:
        check_accounts(binary)
        print("注册、重启登录、重复注册和错误密码验证通过")


if __name__ == "__main__":
    main()
