#include "listener_log.h"
#include "log.h"

using namespace std;

ListenerLog::ListenerLog() : worker_(&ListenerLog::run, this) {}

ListenerLog::~ListenerLog() {
    {
        lock_guard<mutex> lock(mutex_);
        stopping_ = true;
    }
    ready_.notify_one();
    worker_.join();
}

void ListenerLog::record(int error, chrono::milliseconds delay) {
    {
        lock_guard<mutex> lock(mutex_);
        latest_ = {latest_.total + 1, error, delay, chrono::system_clock::now()};
    }
    ready_.notify_one();
}

void ListenerLog::run() {
    uint64_t reported = 0;
    for (;;) {
        Snapshot batch;
        {
            unique_lock<mutex> lock(mutex_);
            ready_.wait(lock, [&] { return stopping_ || latest_.total != reported; });
            if (latest_.total == reported)
                return;
            batch = latest_;
        }
        // 不持有快照锁等待日志文件或队列。期间的新错误合并到下一批。
        const auto time = chrono::duration_cast<chrono::milliseconds>(batch.time.time_since_epoch());
        LOG_ERROR("Listener error %d, retry in %lld ms, count=%llu total=%llu last_unix_ms=%lld",
                  batch.error, static_cast<long long>(batch.delay.count()),
                  static_cast<unsigned long long>(batch.total - reported),
                  static_cast<unsigned long long>(batch.total), static_cast<long long>(time.count()));
        reported = batch.total;
    }
}
