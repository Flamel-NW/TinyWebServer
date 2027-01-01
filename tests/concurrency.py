"""本机联调。使用现有测试库，运行前设置 MYSQL_UNIX_PORT 指向测试实例。"""

import argparse
import concurrent.futures
import contextlib
import http.client
import os
from pathlib import Path
import selectors
import socket
import subprocess
import threading
import time

ROOT = Path(__file__).resolve().parents[1] / "build"
HOST = "127.0.0.1"
PAGES = {path: (ROOT / "root" / (path[1:] or "judge.html")).read_bytes()
         for path in ("/", "/log.html", "/register.html", "/favicon.ico", "/frame.jpg")}


def get_page(port, path, barrier=None, wait_close=False):
    conn = http.client.HTTPConnection(HOST, port, timeout=8)
    probe = None
    try:
        conn.connect()
        # Reactor 可先写完正文、再由事件循环关闭 fd，采样前须等到对端 EOF。
        if wait_close:
            probe = conn.sock.dup()
        if barrier:
            barrier.wait(timeout=10)
        conn.request("GET", path, headers={"Connection": "close"})
        reply = conn.getresponse()
        if (reply.status != 200 or reply.length != len(PAGES[path])
                or reply.read() != PAGES[path]):
            raise RuntimeError(f"{path} 状态或响应内容不符，状态码 {reply.status}")
        if probe is not None and probe.recv(1):
            raise RuntimeError("响应正文后有额外数据")
    finally:
        if probe is not None:
            probe.close()
        conn.close()


@contextlib.contextmanager
def server(binary, actor, mode, cwd=ROOT, extra_args=(), *, stderr=None):
    with socket.socket() as sock:
        sock.bind((HOST, 0))
        port = sock.getsockname()[1]
    cmd = [str(binary), "-p", str(port), "-a", str(actor), "-m", str(mode), "-l", "1", *extra_args]
    proc = subprocess.Popen(cmd, cwd=cwd, stderr=stderr)
    try:
        for _ in range(150):
            if proc.poll() is not None:
                raise RuntimeError(f"服务提前退出 {proc.returncode}")
            try:
                get_page(port, "/", wait_close=True)
                break
            except ConnectionRefusedError:
                time.sleep(0.04)
        else:
            raise TimeoutError("启动超时")
        yield proc, port
    finally:
        if proc.poll() is None:
            proc.terminate()
        try:
            status = proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            raise
        if status:
            raise RuntimeError(f"进程退出码异常 {status}")


def fd_count(proc):
    return len(list(Path(f"/proc/{proc.pid}/fd").iterdir()))


def main_cpu_ns(pid):
    # 主线程运行 epoll 事件循环。只统计实际占用 CPU 的时间，排除等待和工作线程。
    return int(Path(f"/proc/{pid}/task/{pid}/schedstat").read_text().split()[0])


def keep_alive(sock):
    sock.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n")
    with http.client.HTTPResponse(sock) as reply:
        reply.begin()
        if reply.status != 200 or reply.will_close or reply.read() != PAGES["/"]:
            raise RuntimeError("空闲长连接未能复用或首页内容不符")


def short_requests(port, clients, count):
    # 固定并发窗口。延迟从开始建连算到读完响应并收到服务端 EOF。
    latencies = []
    with selectors.DefaultSelector() as pending:
        try:
            while len(latencies) < count:
                while len(pending.get_map()) < min(clients, count - len(latencies)):
                    start = time.perf_counter_ns()
                    sock = socket.create_connection((HOST, port), timeout=5)
                    pending.register(sock, selectors.EVENT_READ, (start, bytearray()))
                    sock.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
                    sock.setblocking(False)
                ready = pending.select(timeout=5)
                if not ready:
                    raise TimeoutError("短连接等待首页或 EOF 超时")
                for key, _ in ready:
                    sock = key.fileobj
                    start, response = key.data
                    try:
                        chunk = sock.recv(4096)
                    except BlockingIOError:
                        continue
                    if chunk:
                        response.extend(chunk)
                        continue
                    latencies.append((time.perf_counter_ns() - start) / 1000)
                    pending.unregister(sock)
                    sock.close()
                    header, _, body = response.partition(b"\r\n\r\n")
                    if not header.startswith(b"HTTP/1.1 200 ") or body != PAGES["/"]:
                        raise RuntimeError("短连接首页状态或响应正文不符")
        finally:
            for key in pending.get_map().values():
                key.fileobj.close()
    return latencies


def exercise_linger(binary, actor, idle, clients, count):
    with server(binary, actor, 3, extra_args=("-o", "1")) as (proc, port), \
            contextlib.ExitStack() as stack:
        background = []
        for _ in range(idle):
            sock = stack.enter_context(socket.create_connection((HOST, port), timeout=5))
            keep_alive(sock)
            background.append(sock)
        baseline = fd_count(proc)
        before = main_cpu_ns(proc.pid)
        start = time.perf_counter()
        latencies = short_requests(port, clients, count)
        elapsed = time.perf_counter() - start
        # 服务端收到客户端 FIN 后才真正释放延迟关闭的连接。
        for _ in range(100):
            if fd_count(proc) == baseline:
                break
            time.sleep(0.02)
        else:
            raise RuntimeError("短连接未回收或背景连接意外关闭")
        cpu = main_cpu_ns(proc.pid) - before
        keep_alive(background[0])
        keep_alive(background[-1])
    latencies.sort()
    return dict(requests=count, rps=round(count / elapsed), idle_connections=idle,
                p99_us=round(latencies[(99 * count - 1) // 100]),
                loop_cpu_us=round(cpu / count / 1000, 3))


def exercise(binary, actor, mode, clients, rounds):
    with server(binary, actor, mode) as (proc, port):
        baseline = fd_count(proc)
        barrier = threading.Barrier(clients)
        paths = list(PAGES)

        def client(i):
            for n in range(rounds):
                get_page(port, paths[(i + n) % len(paths)], barrier if n == 0 else None)

        with concurrent.futures.ThreadPoolExecutor(max_workers=clients) as pool:
            list(pool.map(client, range(clients)))

        # 中途关闭大文件下载，验证异常关闭也会释放文件映射。
        for _ in range(4):
            with socket.create_connection((HOST, port), timeout=5) as sock:
                sock.sendall(b"GET /xxx.mp4 HTTP/1.1\r\nHost: localhost\r\n\r\n")
                if not sock.recv(512).startswith(b"HTTP/1.1 200"):
                    raise RuntimeError("大文件响应失败")
        get_page(port, "/", wait_close=True)
        for _ in range(100):
            if fd_count(proc) == baseline and "xxx.mp4" not in Path(f"/proc/{proc.pid}/maps").read_text():
                break
            time.sleep(0.02)
        else:
            mapped = "xxx.mp4" in Path(f"/proc/{proc.pid}/maps").read_text()
            raise RuntimeError(f"连接或文件映射没有回收，初始 fd={baseline} 当前 fd={fd_count(proc)} 映射={mapped}")
    print(f"actor={actor} mode={mode} 请求={clients * rounds} 并发={clients} "
          f"fd={baseline} 回收和 SIGTERM 通过", flush=True)


def check_timeouts(binary, actor):
    with server(binary, actor, 3) as (proc, port):
        baseline = fd_count(proc)
        # 404 响应后关闭，下一次接入通常会复用刚释放的 fd。
        with socket.create_connection((HOST, port), timeout=5) as old:
            old.sendall(b"GET /missing.html HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
            missing = http.client.HTTPResponse(old)
            missing.begin()
            if missing.status != 404 or not missing.read() or old.recv(1):
                raise RuntimeError("404 响应或连接关闭异常")

        with socket.create_connection((HOST, port), timeout=20) as active, \
                socket.create_connection((HOST, port), timeout=20) as idle:
            start = time.monotonic()
            active.sendall(b"GET / HTTP/1.1\r\n")
            time.sleep(8)
            active.sendall(b"Host: localhost\r\n")
            if idle.recv(1):
                raise RuntimeError("空闲连接返回了意外数据")
            elapsed = time.monotonic() - start
            if not 14.5 <= elapsed <= 18:
                raise RuntimeError(f"空闲连接超时时间异常 {elapsed:.2f}s")
            active.sendall(b"Connection: close\r\n\r\n")
            reply = http.client.HTTPResponse(active)
            reply.begin()
            if reply.status != 200 or reply.read() != PAGES["/"]:
                raise RuntimeError("已续期的连接没有正确返回首页")
        get_page(port, "/", wait_close=True)
        if fd_count(proc) != baseline:
            raise RuntimeError("定时器回收后仍有遗留连接")
    print(f"actor={actor} 空闲超时 {elapsed:.2f}s，活动连接续期通过", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--clients", type=int, default=32)
    parser.add_argument("--rounds", type=int, default=16)
    parser.add_argument("--timeouts", action="store_true", help="额外验证空闲超时、续期与混合连接延迟关闭")
    args = parser.parse_args()
    if not Path(os.environ.get("MYSQL_UNIX_PORT", "")).is_socket():
        parser.error("请用 MYSQL_UNIX_PORT 指定本地 MySQL 测试套接字")
    for actor in (0, 1):
        for mode in range(4):
            exercise(args.binary.resolve(), actor, mode, args.clients, args.rounds)
    if args.timeouts:
        for actor in (0, 1):
            exercise_linger(args.binary.resolve(), actor, 128, 16, 128)
            print(f"actor={actor} 延迟关闭下 128 条长连接与 128 次短连接请求通过", flush=True)
        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            checks = [pool.submit(check_timeouts, args.binary.resolve(), actor) for actor in (0, 1)]
            for check in checks:
                check.result()


if __name__ == "__main__":
    main()
