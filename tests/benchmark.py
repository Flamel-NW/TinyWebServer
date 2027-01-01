"""对本机 TinyWebServer 做隔离测试。依赖 Linux /proc 和 MySQL 8，长连接吞吐测试还需 wrk。"""

import argparse
import json
import os
from pathlib import Path
import resource
import secrets
import shutil
import statistics
import subprocess
import tempfile
import time

from concurrency import HOST, PAGES, exercise_linger, get_page, main_cpu_ns, server
from database_integration import SCHEMA, mysql_instance, sql

# 只在结束时读取统计数据，不在 wrk 的每次响应路径中运行 Lua。
REPORT = """
done = function(summary, latency, requests)
    local e = summary.errors
    print(string.format("RESULT %d %d %d %d %d %d", summary.requests, summary.duration,
          latency:percentile(50), latency:percentile(95), latency:percentile(99),
          e.connect + e.read + e.write + e.timeout + e.status))
end
"""


def rss_kib(pid):
    with open(f"/proc/{pid}/smaps_rollup") as f:
        for line in f:
            if line.startswith("Rss:"):
                return int(line.split()[1])
    raise RuntimeError("无法读取服务进程 RSS")


def measure(pid, port, script, clients, seconds, path="/"):
    cmd = ["wrk", "-t", str(min(2, clients)), "-c", str(clients), "-d", f"{seconds}s",
           "-s", str(script), f"http://{HOST}:{port}{path}"]
    samples = []
    before = main_cpu_ns(pid)
    with subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as load:
        deadline = time.monotonic() + seconds + 15
        try:
            while load.poll() is None:
                if time.monotonic() > deadline:
                    raise TimeoutError("wrk 超时")
                samples.append(rss_kib(pid))
                time.sleep(0.05)
            output = load.stdout.read()
        finally:
            if load.poll() is None:
                load.kill()
    elapsed_cpu = main_cpu_ns(pid) - before
    rows = [line.split()[1:] for line in output.splitlines() if line.startswith("RESULT ")]
    if load.returncode or len(rows) != 1:
        raise RuntimeError(output)
    count, duration_us, p50, p95, p99, errors = map(int, rows[0])
    if not count or errors:
        raise RuntimeError(f"wrk 无响应或有 {errors} 次错误\n{output}")
    return dict(requests=count, rps=round(count * 1e6 / duration_us), p50_us=p50,
                p95_us=p95, p99_us=p99, errors=errors, peak_kib=max(samples),
                loop_cpu_us=round(elapsed_cpu / count / 1000, 3))


def run(binary, actor, script, args):
    with server(binary, actor, 3) as (proc, port):
        idle = rss_kib(proc.pid)
        single = measure(proc.pid, port, script, 1, 1, args.path)
        measure(proc.pid, port, script, args.clients, 1, args.path)  # 预热，不计入统计
        row = measure(proc.pid, port, script, args.clients, args.seconds, args.path)
        get_page(port, args.path, wait_close=True)
        row.update(idle_kib=idle, single_p50_us=single["p50_us"])
        return row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binaries", nargs="+", type=Path, help="依次测试的服务可执行文件")
    parser.add_argument("--actor", type=int, choices=(0, 1), help="只测试一种并发模型")
    parser.add_argument("--path", default="/", choices=tuple(PAGES), help="长连接测试的静态资源")
    parser.add_argument("--clients", type=int, default=128)
    parser.add_argument("--seconds", type=int, default=4)
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--idle-connections", type=int, help="启用 -o 1 混合测试，指定空闲长连接数")
    parser.add_argument("--requests", type=int, default=1024, help="混合测试每轮的短连接请求数")
    args = parser.parse_args()
    if args.idle_connections is not None:
        if args.path != "/":
            parser.error("混合测试只支持首页")
        if args.idle_connections < 1 or not 1 <= args.clients <= args.requests or args.rounds < 1:
            parser.error("混合测试的连接数和轮数必须为正，短连接请求数不能低于并发数")
        limit = resource.getrlimit(resource.RLIMIT_NOFILE)[0]
        if args.idle_connections + args.clients + 64 > limit:
            parser.error("文件描述符不足，请提高 ulimit -Sn 或减少连接数")
    elif not shutil.which("wrk"):
        parser.error("需要先安装 wrk")
    elif args.clients < 2 or args.clients % 2 or args.rounds < 1 or args.seconds < 1:
        parser.error("并发数需为正偶数，轮数和秒数需为正整数")
    actors = (0, 1) if args.actor is None else (args.actor,)
    binaries = [binary.resolve(strict=True) for binary in args.binaries]
    os.environ.pop("MYSQL_PWD", None)
    os.environ.pop("TWS_DB_PASSWORD", None)
    with tempfile.TemporaryDirectory(prefix="tws-bench-") as temp:
        work = Path(temp)
        script = work / "report.lua"
        script.write_text(REPORT)
        password = secrets.token_hex(24)
        secret = work / "app.secret"
        secret.write_text(password)
        secret.chmod(0o600)
        os.environ.update(TWS_DB_USER="tws_app", TWS_DB_NAME="tws_test", TWS_DB_PASSWORD_FILE=str(secret))
        with mysql_instance(work):
            sql(f"""CREATE DATABASE tws_test;
                CREATE USER 'tws_app'@'localhost' IDENTIFIED BY '{password}';""", None)
            sql(SCHEMA + "GRANT SELECT, INSERT ON tws_test.user TO 'tws_app'@'localhost'")
            results = {}
            for n in range(args.rounds):
                # 轮换版本顺序，所有负载串行执行。
                start = n % len(binaries)
                for binary in binaries[start:] + binaries[:start]:
                    for actor in actors:
                        if args.idle_connections is None:
                            row = run(binary, actor, script, args)
                        else:
                            row = exercise_linger(binary, actor, args.idle_connections,
                                                  args.clients, args.requests)
                        results.setdefault((binary, actor), []).append(row)
                        print(json.dumps(dict(binary=str(binary), actor=actor, path=args.path, run=n+1, **row)), flush=True)
            for (binary, actor), rows in results.items():
                medians = {k: statistics.median(r[k] for r in rows) for k in rows[0]}
                print(json.dumps(dict(binary=str(binary), actor=actor, path=args.path, run="median", **medians)))


if __name__ == "__main__":
    main()
