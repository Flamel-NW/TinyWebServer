#include "log.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <set>
#include <stdexcept>
#include <string>
#include <sys/file.h>
#include <sys/time.h>
#include <unistd.h>
#include <vector>

using namespace std;
using namespace chrono_literals;
namespace fs = std::filesystem;

namespace {
constexpr time_t january = 1704067200; // 2024-01-01 UTC
atomic<time_t> now{january};
atomic<bool> delay_write{false};
atomic<bool> short_write{false};
atomic<bool> disk_full{false};
atomic<int> fail_after{0};
atomic<bool> fail_truncate{false};
atomic<bool> external_append{false};
atomic<int> stderr_records{0};
promise<void> entered;
promise<void> resume_writer;

void check(bool ok, const char* message) {
    if (!ok)
        throw runtime_error(message);
}

struct TempDir {
    fs::path path;
    TempDir() {
        char name[] = "/tmp/tws-log-XXXXXX";
        check(mkdtemp(name) != nullptr, "无法创建日志测试目录");
        path = name;
    }
    ~TempDir() {
        Log::get_instance()->shutdown();
        fs::remove_all(path);
    }
};

size_t fd_count() {
    return distance(fs::directory_iterator("/proc/self/fd"), fs::directory_iterator{});
}

vector<string> messages(const fs::path& path) {
    ifstream input(path);
    check(input.good(), "缺少日志文件");
    vector<string> result;
    string line;
    while (getline(input, line)) {
        const auto prefix = line.find("]: ");
        check(prefix != string::npos && !input.eof(), "日志缺少前缀或换行符");
        result.push_back(line.substr(prefix + 3));
    }
    return result;
}

void test_rotation(const fs::path& dir, int capacity) {
    auto log = Log::get_instance();
    const auto base = dir / "2024_01_01_ServerLog";
    const auto before = fd_count();
    check(log->init((dir / "ServerLog").c_str(), false, 128, 2, capacity), "日志初始化失败");
    for (int i = 0; i < 200; ++i) {
        check(LOG_INFO("row %d", i), "拒绝了日志记录");
        if (i % 20 == 19) {
            log->flush();
            check(fd_count() == before + 1, "轮转后文件描述符数量异常");
        }
    }
    for (int part = 0; part < 100; ++part) {
        auto lines = messages(part ? base.string() + "." + to_string(part) : base.string());
        check(lines == vector<string>{"row " + to_string(2 * part), "row " + to_string(2 * part + 1)},
              "轮转行数或顺序错误");
    }
    now = january + 31 * 86400;
    check(LOG_WARN("month"), "跨月写入失败");
    log->shutdown();
    check(messages(dir / "2024_02_01_ServerLog") == vector<string>{"month"}, "同日跨月未轮转");
    check(fd_count() == before, "关闭后未释放文件描述符");
    now = january;
}

void test_failures(const fs::path& dir, int capacity) {
    auto log = Log::get_instance();
    auto base = dir / "2024_01_01_Fallback";
    auto next = base.string() + ".1";
    fs::create_directory(next); // 固定制造打开失败，即便测试由 root 执行。
    check(log->init((dir / "Fallback").c_str(), false, 128, 1, capacity), "初始化失败");
    LOG_INFO("first");
    LOG_INFO("fallback");
    log->flush();
    check(messages(base) == vector<string>{"first", "fallback"}, "轮转失败未保留旧文件");
    fs::remove(next);
    LOG_INFO("recovered");
    log->shutdown();
    check(messages(next) == vector<string>{"recovered"}, "故障恢复后没有继续轮转");

    auto missing = dir / "missing";
    check(log->init((missing / "Log").c_str(), false, 128, 2, capacity), "首次打开失败未降级");
    LOG_ERROR("stderr fallback");
    log->flush();
    check(stderr_records == 1, "首次打开失败时没有写入标准错误流");
    fs::create_directory(missing);
    disk_full = true;
    LOG_ERROR("disk full");
    LOG_ERROR("still full");
    log->flush();
    disk_full = false;
    check(stderr_records == 3, "文件写入失败时没有降级");
    LOG_INFO("file available");
    log->shutdown();
    check(!fs::exists(missing / "2024_01_01_Log.1"), "持续故障创建了额外的分卷");
    check(messages(missing / "2024_01_01_Log") == vector<string>{"file available"}, "未恢复输出文件");
}

void test_format(const fs::path& dir, int capacity) {
    auto log = Log::get_instance();
    auto deep = dir / string(160, 'd');
    fs::create_directory(deep);
    auto file = deep / "2024_01_01_Limit";
    check(log->init((deep / "Limit").c_str(), false, 64, 10, capacity), "长路径初始化失败");
    short_write = true;
    LOG_ERROR("%s", string(100000, 'x').c_str());
    log->flush();
    check(fs::file_size(file) == 64, "超长行没有按上限截断");
    LOG_DEBUG("next\nline");
    LOG_WARN("%lc", static_cast<wint_t>(0x4e00)); // 默认 C locale 无法编码该宽字符
    LOG_INFO("end");
    log->shutdown();
    short_write = false;
    auto rows = messages(file);
    check(rows.size() == 4 && rows[0].find("[truncated]") != string::npos &&
          rows[1] == "next line" && rows[2] == "[format error]" && rows[3] == "end",
          "截断、格式化失败、短写或换行处理错误");
    check(!log->init("Limit", false, 0) && !log->init("Limit", false, 64, 0), "接受了无效参数");
    check(log->init("Limit", true) && !LOG_INFO("disabled"), "关闭日志后仍接收记录");
}

void test_utf8(const fs::path& dir, int capacity) {
    const int limit = 2000;
    const string prefix = "2024-01-01 00:00:00.123456 [error]: ";
    const string marker = "[truncated]";
    const auto available = limit - prefix.size() - 1;
    const auto cut = available - marker.size();
    auto log = Log::get_instance();
    check(log->init((dir / "Utf8").c_str(), false, limit, 100, capacity), "UTF-8 日志初始化失败");
    short_write = true;
    string expected;
    auto record = [&](const string& input, const string& body) {
        check(LOG_ERROR("%s", input.c_str()), "UTF-8 日志写入失败");
        expected += prefix + body + '\n';
    };

    // 复现默认行长下 900 个汉字的截断，并检查每种字符内的所有切点。
    string chinese;
    for (int i = 0; i < 900; ++i)
        chinese += "字";
    record(chinese, chinese.substr(0, cut / 3 * 3) + marker);
    for (const string token : {"é", "中", "🚀"}) {
        for (size_t split = 0; split < token.size(); ++split) {
            const string kept = string(cut - split - token.size(), 'a') + token;
            record(kept + token + string(marker.size(), 'b'), kept + marker);
        }
        const string exact = string(available - token.size(), 'x') + token;
        record(exact, exact);
    }
    log->shutdown();
    short_write = false;
    ifstream file(dir / "2024_01_01_Utf8", ios::binary);
    const string actual((istreambuf_iterator<char>(file)), {});
    check(actual == expected, "UTF-8 日志截断位置、标记、长度或换行不正确");
}

string contents(const fs::path& path) {
    ifstream file(path, ios::binary);
    check(file.good(), "缺少日志分卷");
    return string(istreambuf_iterator<char>(file), {});
}

struct CaptureStderr {
    int saved = dup(STDERR_FILENO);
    explicit CaptureStderr(const fs::path& path) {
        const int file = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        check(saved >= 0 && file >= 0 && dup2(file, STDERR_FILENO) >= 0, "无法捕获标准错误流");
        close(file);
    }
    ~CaptureStderr() {
        fflush(stderr);
        dup2(saved, STDERR_FILENO);
        close(saved);
    }
};

void test_partial_write(const fs::path& dir, int capacity) {
    const auto before = fd_count();
    auto log = Log::get_instance();
    const auto base = dir / "2024_01_01_Partial";
    const auto fallback = dir / "stderr";
    const string prefix = "2024-01-01 00:00:00.123456 [error]: ";
    const string body = "中文é🚀";
    string expected;
    {
        CaptureStderr capture(fallback);
        check(log->init((dir / "Partial").c_str(), false, 128, 2, capacity), "日志初始化失败");
        LOG_ERROR("before");
        log->flush();
        short_write = true; // 备用输出也需要循环写完。
        // 包含前缀、2–4 字节字符内部和只差换行的短写，下一次写入固定返回 ENOSPC。
        for (size_t split = 0; split <= body.size(); ++split) {
            fail_after = static_cast<int>(prefix.size() + split);
            check(LOG_ERROR("%s", body.c_str()), "短写记录未被接受");
            log->flush();
            check(fail_after == 0, "未触发短写后的磁盘写满");
            expected += prefix + body + '\n';
        }
        LOG_ERROR("恢复");
        LOG_ERROR("rotated");
        log->shutdown();
        short_write = false;
    }
    const auto output = contents(fallback);
    const auto start = output.find(prefix);
    check(start != string::npos && output.substr(start) == expected, "备用输出缺少完整的 UTF-8 记录");
    check(contents(base) == prefix + "before\n" + prefix + "恢复\n", "原卷残留半行或覆盖了已有记录");
    check(contents(base.string() + ".1") == prefix + "rotated\n", "失败记录错误计入轮转行数");
    check(fd_count() == before, "短写恢复后描述符泄漏");
}

void test_partial_isolation(const fs::path& dir, int capacity) {
    auto log = Log::get_instance();
    const string prefix = "2024-01-01 00:00:00.123456 [error]: ";
    const string original = prefix + "中文\n";
    const int cut = static_cast<int>(prefix.size()) + 1;
    for (bool shared : {false, true}) {
        const string name = shared ? "Changed" : "Unrepaired";
        const auto base = dir / ("2024_01_01_" + name);
        const auto next = base.string() + ".1";
        const auto fallback = dir / (name + ".stderr");
        const string prior = prefix + "prior\n";
        ofstream(base) << prior;
        {
            CaptureStderr capture(fallback);
            check(log->init((dir / name).c_str(), false, 128, 10, capacity), "日志初始化失败");
            fail_truncate = !shared;
            external_append = shared;
            fail_after = cut;
            LOG_ERROR("中文");
            log->flush();
            fail_truncate = false;
            // 新分卷仍不可用时继续整行降级，不能退回到已经损坏的旧卷。
            fs::create_directory(next);
            LOG_ERROR("等待换卷");
            log->flush();
            fs::remove(next);
            LOG_ERROR("next");
            log->shutdown();
        }
        const string damaged = prior + original.substr(0, cut) + (shared ? "other" : "");
        check(contents(base) == damaged, "无法安全修复时改动了旧卷");
        const auto output = contents(fallback);
        check(output.find("partial record") != string::npos &&
              output.find(original + prefix + "等待换卷\n") != string::npos,
              "未提示残行或故障记录未完整降级");
        check(contents(next) == prefix + "next\n", "后续记录未与残行隔离");
        check(log->init((dir / name).c_str(), false, 128, 10, capacity), "日志重新打开失败");
        LOG_ERROR("restart");
        log->shutdown();
        check(contents(base) == damaged && contents(next) == prefix + "next\n" + prefix + "restart\n",
              "重启后向残行追加了记录");
    }
}

void test_partial_concurrent(const fs::path& dir, int capacity) {
    auto log = Log::get_instance();
    const auto base = dir / "2024_01_01_Shared";
    const auto fallback = dir / "shared.stderr";
    const string prefix = "2024-01-01 00:00:00.123456 [error]: ";
    ofstream(base) << "another writer\n";
    const int busy = open(base.c_str(), O_WRONLY);
    check(busy >= 0 && flock(busy, LOCK_EX | LOCK_NB) == 0, "无法占用原日志分卷");
    constexpr int producers = 8, count = 256;
    {
        CaptureStderr capture(fallback);
        check(log->init((dir / "Shared").c_str(), false, 128, 10000, capacity), "日志初始化失败");
        fail_after = static_cast<int>(prefix.size()) + 1;
        vector<future<void>> workers;
        for (int i = 0; i < producers; ++i) {
            workers.push_back(async(launch::async, [i] {
                for (int n = 0; n < count; ++n)
                    check(LOG_ERROR("中文 %d", i * count + n), "并发故障测试拒绝日志");
            }));
        }
        for (auto& worker : workers)
            worker.get();
        log->shutdown();
    }
    close(busy);
    check(contents(base) == "another writer\n", "改写了其他写入者持锁的分卷");
    set<string> expected;
    for (int n = 0; n < producers * count; ++n)
        expected.insert(prefix + "中文 " + to_string(n));
    for (const auto& path : {fallback, fs::path(base.string() + ".1")}) {
        ifstream in(path);
        string line;
        while (getline(in, line)) {
            if (path == fallback && line.rfind("Log ", 0) == 0)
                continue; // 诊断和队列统计
            check(!in.eof() && expected.erase(line) == 1, "并发故障后记录损坏或重复");
        }
        if (path == fallback)
            check(expected.size() == producers * count - 1, "备用输出记录数异常");
    }
    check(expected.empty(), "并发故障后日志丢失");
}

void test_concurrent(const fs::path& dir, int capacity) {
    auto log = Log::get_instance();
    constexpr int producers = 8, per_thread = 1000, split = 113;
    check(log->init((dir / "Parallel").c_str(), false, 100, split, capacity), "初始化失败");
    vector<future<void>> workers;
    for (int i = 0; i < producers; ++i) {
        workers.push_back(async(launch::async, [=] {
            for (int n = 0; n < per_thread; ++n)
                check(LOG_INFO("%d %d", i, n), "并发写入失败");
        }));
    }
    for (auto& worker : workers)
        worker.get();
    // 不显式 flush，直接验证停机排空。
    log->shutdown();
    log->shutdown();
    check(!LOG_INFO("late"), "停机后仍接受日志");
    int seen[producers]{};
    for (int start = 0; start < producers * per_thread; start += split) {
        string file = "2024_01_01_Parallel";
        if (start)
            file += "." + to_string(start / split);
        auto rows = messages(dir / file);
        check(rows.size() == static_cast<size_t>(min(split, producers * per_thread - start)),
              "并发轮转条数错误");
        for (const auto& row : rows) {
            const int id = stoi(row);
            check(id >= 0 && id < producers && row == to_string(id) + " " + to_string(seen[id]++),
                  "并发写入出现乱序、重复或丢失");
        }
    }
    for (int count : seen)
        check(count == per_thread, "停机未排空");
    cout << "日志并发生产者=" << producers << " 记录=" << producers * per_thread
         << " 队满等待=" << log->full_waits() << '\n';
}

void test_backpressure(const fs::path& dir, bool shutdown_pending) {
    auto log = Log::get_instance();
    check(log->init((dir / "Queue").c_str(), false, 128, 10, 1), "初始化失败");
    delay_write = true;
    LOG_INFO("one");
    entered.get_future().wait();
    LOG_INFO("two");
    if (shutdown_pending) {
        auto stopping = async(launch::async, [log] { log->shutdown(); });
        const auto status = stopping.wait_for(100ms);
        resume_writer.set_value();
        stopping.get();
        check(status == future_status::timeout &&
              messages(dir / "2024_01_01_Queue") == vector<string>{"one", "two"},
              "在途写入或队列未排空时停机返回");
        return;
    }
    auto third = async(launch::async, [] { return LOG_INFO("three"); });
    const auto status = third.wait_for(100ms);
    resume_writer.set_value();
    check(status == future_status::timeout && third.get(), "队满未阻塞或丢弃记录");
    log->flush();
    check(log->full_waits() > 0, "未记录队满次数");
    check(messages(dir / "2024_01_01_Queue") == vector<string>{"one", "two", "three"},
          "flush 未等到全部记录写出或队满导致乱序");
    log->shutdown();
}
}

// 仅替换测试目标的时间和写入调用，覆盖跨月、短写和消费者暂时停顿。
extern "C" int __wrap_gettimeofday(timeval* tv, void*) {
    tv->tv_sec = now;
    tv->tv_usec = 123456;
    return 0;
}

extern "C" int __real_ftruncate(int, off_t);
extern "C" int __wrap_ftruncate(int fd, off_t size) {
    if (fail_truncate) {
        errno = EIO;
        return -1;
    }
    return __real_ftruncate(fd, size);
}

extern "C" ssize_t __real_write(int, const void*, size_t);
extern "C" ssize_t __wrap_write(int fd, const void* data, size_t size) {
    if (fd == STDERR_FILENO)
        ++stderr_records;
    if (fd > STDERR_FILENO && disk_full) {
        errno = ENOSPC;
        return -1;
    }
    if (fd > STDERR_FILENO) {
        const int limit = fail_after.exchange(0);
        if (limit > 0) {
            fail_after = -1;
            return __real_write(fd, data, min(size, static_cast<size_t>(limit)));
        }
        if (limit < 0) {
            if (external_append.exchange(false))
                __real_write(fd, "other", 5);
            errno = ENOSPC;
            return -1;
        }
    }
    if (fd > STDERR_FILENO && delay_write.exchange(false)) {
        entered.set_value();
        resume_writer.get_future().wait();
    }
    if (short_write)
        size = min<size_t>(size, 7);
    return __real_write(fd, data, size);
}

int main(int argc, char** argv) try {
    setenv("TZ", "UTC", 1);
    tzset();
    TempDir work;
    if (argc != 2)
        return 1;
    const string mode = argv[1];
    if (mode == "pressure" || mode == "drain") {
        test_backpressure(work.path, mode == "drain");
    } else if (mode == "utf8_sync" || mode == "utf8_async") {
        test_utf8(work.path, mode == "utf8_async" ? 2 : 0);
    } else if (mode == "partial_sync" || mode == "partial_async") {
        const int capacity = mode == "partial_async" ? 2 : 0;
        test_partial_write(work.path, capacity);
        test_partial_isolation(work.path, capacity);
        test_partial_concurrent(work.path, capacity);
    } else {
        const int capacity = mode == "async" ? 2 : 0;
        test_rotation(work.path, capacity);
        test_failures(work.path, capacity);
        test_format(work.path, capacity);
        test_concurrent(work.path, capacity);
    }
    return 0;
} catch (const exception& error) {
    cerr << error.what() << '\n';
    return 1;
}
