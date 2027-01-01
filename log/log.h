#ifndef LOG_H
#define LOG_H

#include <cstddef>
#include <memory>
#include <mutex>

#define LOG_DEBUG(...) Log::get_instance()->write_log(0, __VA_ARGS__)
#define LOG_INFO(...)  Log::get_instance()->write_log(1, __VA_ARGS__)
#define LOG_WARN(...)  Log::get_instance()->write_log(2, __VA_ARGS__)
#define LOG_ERROR(...) Log::get_instance()->write_log(3, __VA_ARGS__)

class Log {
public:
    static Log* get_instance();

    // buf_size 为含前缀和换行的单行字节上限。队列容量为 0 时同步输出。
    bool init(const char* filename, bool close_log = false, int buf_size = 8192,
              int max_lines = 5000000, int max_queue_size = 0);
    // 格式化正文为有效 UTF-8 时，超长行只在完整码点之间截断。
    bool write_log(int level, const char* format, ...) __attribute__((format(printf, 3, 4)));

    // flush 等待之前接收的记录写入系统。shutdown 还会停止接收、排空并回收写线程。
    void flush();
    void shutdown();
    std::size_t full_waits() const;

private:
    Log() = default;
    ~Log();
    struct State;

    // 串行化提交和生命周期操作，后台消费者不需要此锁。
    mutable std::mutex mutex_;
    std::unique_ptr<State> state_;
    std::size_t last_waits_ = 0;
};

#endif
