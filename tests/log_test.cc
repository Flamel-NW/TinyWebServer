#include "log.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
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

extern "C" ssize_t __real_write(int, const void*, size_t);
extern "C" ssize_t __wrap_write(int fd, const void* data, size_t size) {
    if (fd == STDERR_FILENO)
        ++stderr_records;
    if (fd > STDERR_FILENO && disk_full) {
        errno = ENOSPC;
        return -1;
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
