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

from concurrency import HOST, ROOT, fd_count, get_page, server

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


def check_pipeline_limit(port):
    # 首个响应仍在发送队列中时提交下一条请求，提前拒绝不能复位前一个响应。
    image = (ASSETS / "frame.jpg").read_bytes()
    for size in (65536, 65537, 102400):
        with socket.socket() as sock, sock.makefile("rb") as stream:
            sock.settimeout(4)
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 16384)
            sock.connect((HOST, port))
            sock.sendall(b"GET /frame.jpg HTTP/1.1\r\nHost: localhost\r\n\r\n")
            if stream.readline() != b"HTTP/1.1 200 OK\r\n":
                raise RuntimeError("流水线首条请求失败")
            first = http.client.parse_headers(stream)
            sock.sendall(b"POST /5 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n"
                         + f"Content-Length: {size}\r\n\r\n".encode() + b"x" * size)
            time.sleep(.05)  # 模拟慢读客户端
            if int(first["Content-Length"]) != len(image) or stream.read(len(image)) != image:
                raise RuntimeError(f"后续 {size} 字节的请求截断了首条响应")
            status = 200 if size == 65536 else 413
            body = (ASSETS / "picture.html").read_bytes() if status == 200 else b"413 Payload Too Large\n"
            if not stream.readline().startswith(f"HTTP/1.1 {status} ".encode()):
                raise RuntimeError(f"第二条响应应为 {status}")
            second = http.client.parse_headers(stream)
            if int(second["Content-Length"]) != len(body) or stream.read() != body:
                raise RuntimeError("第二条响应不完整或连接未正常结束")


def check_expect(port):
    headers = (b"POST /5 HTTP/1.1\r\nHost: localhost\r\neXpEcT: 100-CoNtInUe\r\n"
               b"Content-Length: 10\r\n\r\n")
    with socket.create_connection((HOST, port), timeout=2) as sock, sock.makefile("rb") as stream:
        sock.sendall(headers)
        if stream.readline() != b"HTTP/1.1 100 Continue\r\n" or stream.readline() != b"\r\n":
            raise RuntimeError("等待正文前缺少 100 Continue")
        sock.sendall(b"view=photoGET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
        for page in ("picture.html", "judge.html"):
            if stream.readline() != b"HTTP/1.1 200 OK\r\n":
                raise RuntimeError("100 之后的最终响应或长连接状态错误")
            length = int(http.client.parse_headers(stream)["Content-Length"])
            if stream.read(length) != (ASSETS / page).read_bytes():
                raise RuntimeError("100 之后的响应正文不完整")
        if stream.read(1):
            raise RuntimeError("出现多余的最终响应")

    # 直接读取首个状态行，避免 HTTP 客户端自动跳过误发的中间响应。
    for request, expected in ((headers.replace(b"10\r\n", b"65537\r\n"), 413),
                              (headers.replace(b"100-CoNtInUe", b"unsupported"), 417)):
        with socket.create_connection((HOST, port), timeout=2) as sock, sock.makefile("rb") as stream:
            sock.sendall(request)
            if not stream.readline().startswith(f"HTTP/1.1 {expected} ".encode()):
                raise RuntimeError(f"Expect 请求应直接返回 {expected}")
            fields = http.client.parse_headers(stream)
            if len(stream.read()) != int(fields["Content-Length"]):
                raise RuntimeError("Expect 错误响应长度或关闭状态异常")


def check_linger(binary, actor, linger):
    with server(binary, actor, 3, extra_args=("-o", str(linger))) as (proc, port), socket.socket() as slow:
        # 就绪探测的对端关闭事件可能仍在队列中，先等它被回收。
        slow.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        slow.settimeout(5)
        time.sleep(.05)
        baseline = fd_count(proc)
        slow.connect((HOST, port))
        slow.sendall(b"GET /frame.jpg HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
        reply = http.client.HTTPResponse(slow)
        reply.begin()
        if reply.status != 200:
            raise RuntimeError("慢读图片请求失败")
        start = time.monotonic()
        get_page(port, "/", wait_close=True)
        elapsed = time.monotonic() - start
        if elapsed >= .65:
            raise RuntimeError(f"慢读连接阻塞了其他请求 {elapsed:.3f}s")
        if linger and fd_count(proc) <= baseline:
            raise RuntimeError("开启延迟关闭后未保留慢读连接")
        while fd_count(proc) != baseline:
            if time.monotonic() - start > 2.5:
                raise RuntimeError("延迟关闭后 fd 未按时回收")
            time.sleep(.02)
        if linger and time.monotonic() - start < .75:
            raise RuntimeError("对端未关闭却提前结束延迟等待")
        if reply.read() != (ASSETS / "frame.jpg").read_bytes() or slow.recv(1):
            raise RuntimeError("延迟关闭导致正文丢失或连接未关闭")
    print(f"actor={actor} linger={linger} 并行首页 {elapsed*1000:.2f} ms，慢读正文和回收通过", flush=True)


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


def check_download_shutdown(binary, actor, *, stalled=False, late=False, mode=3, linger=0,
                            second=b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n"):
    with server(binary, actor, mode, extra_args=("-o", str(linger))) as (proc, port), \
            socket.socket() as sock, sock.makefile("rb") as stream, \
            closing(http.client.HTTPConnection(HOST, port, timeout=3)) as idle:
        check_page(idle, "/", "judge.html")
        sock.settimeout(8)
        if late:
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 16384)
        sock.connect((HOST, port))
        # 只读取响应头，留足够大的正文迫使服务器等待 EPOLLOUT。
        first = b"GET /xxx.mp4 HTTP/1.1\r\nHost: localhost\r\n\r\n"
        sock.sendall(first if late else first + second)
        if stream.readline() != b"HTTP/1.1 200 OK\r\n":
            raise RuntimeError("停机下载响应头异常")
        length = int(http.client.parse_headers(stream)["Content-Length"])
        path = ASSETS / "xxx.mp4"
        if length != path.stat().st_size:
            raise RuntimeError("停机下载长度异常")
        if late:
            # 此时服务正在写第一个响应，第二条请求还在内核接收缓冲区。
            sock.sendall(second)
            time.sleep(.04)
        start = time.monotonic()
        proc.send_signal(signal.SIGINT if stalled else signal.SIGTERM)
        if idle.sock is None or idle.sock.recv(1):
            raise RuntimeError("停机未关闭空闲连接")
        if stalled:
            time.sleep(2)
            proc.terminate()
            if proc.wait(timeout=8) != 0 or not 4.5 <= time.monotonic() - start <= 6.5:
                raise RuntimeError("未按排空期限停止慢读连接")
        else:
            with path.open("rb") as src:
                while chunk := src.read(65536):
                    if stream.read(len(chunk)) != chunk:
                        raise RuntimeError("停机丢失尚未写完的正文")
            if stream.read(1) or proc.wait(timeout=3) != 0:
                raise RuntimeError("停机后仍派发流水线请求或未及时退出")
    print(f"actor={actor} mode={mode} linger={linger} 停机下载 stalled={stalled} late={late} 通过",
          flush=True)


def check_buffered_shutdown(binary, actor, mode, linger):
    # 图片能一次交给内核，但接收窗口不足以容纳整个响应。等服务重新等读后再停机。
    with server(binary, actor, mode, extra_args=("-o", str(linger))) as (proc, port), \
            socket.socket() as sock, sock.makefile("rb") as stream:
        sock.settimeout(3)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 16384)
        sock.connect((HOST, port))
        sock.sendall(b"GET /frame.jpg HTTP/1.1\r\nHost: localhost\r\n\r\n")
        if stream.readline() != b"HTTP/1.1 200 OK\r\n":
            raise RuntimeError("长连接首条响应状态异常")
        headers = http.client.parse_headers(stream)
        expected = (ASSETS / "frame.jpg").read_bytes()
        if int(headers["Content-Length"]) != len(expected) or headers["Connection"] != "keep-alive":
            raise RuntimeError("未建立预期的长连接")
        time.sleep(.05)
        proc.terminate()
        sock.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
        time.sleep(.06)
        if stream.read(len(expected)) != expected or stream.read(1):
            raise RuntimeError("已交给内核的响应被截断或停机后仍派发了下一请求")
        sock.shutdown(socket.SHUT_WR)
        if proc.wait(timeout=3) != 0:
            raise RuntimeError("长连接未正常排空")


def check_incomplete_shutdown(binary, actor):
    with server(binary, actor, 3) as (proc, port), \
            socket.create_connection((HOST, port), timeout=3) as sock:
        sock.sendall(b"POST /5 HTTP/1.1\r\nHost: localhost\r\n"
                     b"Content-Length: 10\r\nExpect: 100-continue\r\n\r\n")
        interim = b"HTTP/1.1 100 Continue\r\n\r\n"
        if sock.recv(len(interim), socket.MSG_WAITALL) != interim:
            raise RuntimeError("未收到中间响应")
        proc.terminate()
        if sock.recv(1) or proc.wait(timeout=3) != 0:
            raise RuntimeError("停机时不应继续等待首条请求的正文")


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


def check_withdrawn_page(binary):
    with tempfile.TemporaryDirectory() as work:
        src = Path(work) / "src/build/root"
        dst = Path(work) / "output/root"
        src.mkdir(parents=True)
        # 首次发布前 root 尚不存在，父目录通过软链接访问。
        runtime = Path(work) / "runtime"
        runtime.mkdir()
        dst.parent.symlink_to(runtime, target_is_directory=True)
        (src / "withdrawn.html").write_bytes(b"withdrawn")
        (src / "withdrawn.html").chmod(0o644)
        (src / "judge.html").write_bytes((ASSETS / "judge.html").read_bytes())
        (src / "judge.html").chmod(0o644)
        sync = [f"-Dweb_source={src}", f"-Dweb_output={dst}",
                "-P", ROOT.parent / "cmake/sync_web_root.cmake"]
        subprocess.run(["cmake", *sync], cwd=work, check=True, timeout=10)
        (src / "withdrawn.html").unlink()
        (dst / "zzz").mkdir()
        (src / "added.html").write_bytes(b"withdrawn")
        (src / "zzz").write_bytes(b"conflict")
        failed = subprocess.run(["cmake", *sync], cwd=work, capture_output=True, timeout=10)
        if failed.returncode == 0 or b"zzz" not in failed.stderr:
            raise RuntimeError("未触发静态资源路径冲突")
        (src / "added.html").unlink()
        (src / "zzz").unlink()
        subprocess.run(["cmake", *sync], cwd=work, check=True, timeout=10)
        subprocess.run(["cmake", "-Dverify=ON", *sync], cwd=work, check=True, timeout=10)
        with server(binary, 1, 3, work, ("-r", str(dst))) as (_, port):
            with closing(http.client.HTTPConnection(HOST, port, timeout=5)) as conn:
                check_page(conn, "/", "judge.html")
                for page in ("/added.html", "/withdrawn.html"):
                    conn.request("GET", page)
                    reply = conn.getresponse()
                    reply.read()
                    if reply.status != 404:
                        raise RuntimeError(f"同步失败后撤回的页面仍可访问 {page}")
    print("输出父目录为软链接时首页正常，撤回的页面均返回 404", flush=True)


def check_accounts(binary):
    name = "测试 " + secrets.token_hex(5)
    password = secrets.token_hex(8) + "+&='"
    form = {"Content-Type": "application/x-www-form-urlencoded; charset=UTF-8"}
    registration = urlencode({"password": password, "user": name}).encode()
    # 晚到的注册不能落库，否则下面首次正常注册会返回重名页。追加正文以覆盖多轮丢弃输入。
    pending = (b"POST /3CGISQL.cgi HTTP/1.1\r\nHost: localhost\r\n"
               b"Content-Type: application/x-www-form-urlencoded\r\nContent-Length: " +
               str(len(registration)).encode() + b"\r\n\r\n" + registration +
               b"POST /5 HTTP/1.1\r\nHost: localhost\r\nContent-Length: 65536\r\n\r\n" + b"x" * 65536)
    for actor in (0, 1):
        check_download_shutdown(binary, actor, late=True, second=pending)
    with server(binary, 0, 0) as (_, port):
        conn = http.client.HTTPConnection(HOST, port, timeout=5)
        try:
            check_page(conn, "/3CGISQL.cgi", "log.html", registration, form)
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
                check_pipeline_limit(port)
                check_expect(port)
                check_half_close(port)
                check_download(port, "xxx.jpg", "image/jpeg")
                check_download(port, "xxx.mp4", "video/mp4")
            print(f"actor={actor} mode={mode} 长连接、100 Continue、半关闭和完整下载通过", flush=True)
        for linger in (0, 1):
            check_linger(binary, actor, linger)
        check_download_shutdown(binary, actor)
        check_download_shutdown(binary, actor, stalled=True)
        check_incomplete_shutdown(binary, actor)
        for mode in (0, 3):
            for linger in (0, 1):
                check_download_shutdown(binary, actor, late=True, mode=mode, linger=linger)
                check_buffered_shutdown(binary, actor, mode, linger)
        print(f"actor={actor} 停机时已交内核的响应完整，未派发后续请求，未完成正文关闭通过", flush=True)
    with tempfile.TemporaryDirectory() as empty:
        # 工作目录没有 root/，默认资源应随二进制一起部署。
        with server(binary, 1, 3, empty) as (_, port):
            check_keep_alive(port)
        result = subprocess.run([binary, "-r", "missing"], cwd=empty, capture_output=True, timeout=5)
        if result.returncode != 1 or b"missing" not in result.stderr:
            raise RuntimeError("无效资源目录未被拒绝")
    check_file_status(binary)
    check_withdrawn_page(binary)
    print("独立目录启动、-r、嵌套目录、4096 字节边界、403、空文件通过", flush=True)
    if args.accounts:
        check_accounts(binary)
        print("注册、重启登录、重复注册和错误密码验证通过")


if __name__ == "__main__":
    main()
