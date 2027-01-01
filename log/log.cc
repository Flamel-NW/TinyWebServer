#include "log.h"
#include "blocking_queue.h"

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <fcntl.h>
#include <future>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>

using namespace std;

namespace {
struct Timestamp {
    tm local{};
    timeval now{};
    char day[32]{};

    bool read() {
        return gettimeofday(&now, nullptr) == 0 && localtime_r(&now.tv_sec, &local) &&
               strftime(day, sizeof(day), "%Y_%m_%d", &local) != 0;
    }
};

struct Record {
    string day;
    string line;
    unique_ptr<promise<void>> barrier;
};

// 保留一字节给换行。vsnprintf 的返回值可能大于实际写入长度。
void finish_line(string& line, size_t prefix, int length) {
    const auto available = line.size() - prefix - 1;
    if (length < 0) {
        line.resize(prefix);
        line.append(string_view("[format error]").substr(0, available));
    } else if (static_cast<size_t>(length) > available) {
        constexpr string_view marker = "[truncated]";
        const auto count = min(marker.size(), available);
        // 先给标记和换行留出空间。首个舍弃字节若为 UTF-8 续字节，退到该字符开头。
        size_t end = prefix + available - count;
        while (end > prefix && (static_cast<unsigned char>(line[end]) & 0xc0) == 0x80)
            --end;
        line.resize(end);
        line.append(marker.substr(0, count));
    } else {
        line.resize(prefix + length);
    }
    for (size_t i = prefix; i < line.size(); ++i)
        if (line[i] == '\r' || line[i] == '\n' || line[i] == '\0')
            line[i] = ' ';
    line.push_back('\n');
}

// 进度只属于当前输出。中途失败时返回已写字节数，并保留失败原因。
size_t write_line(int fd, string_view line) {
    size_t written = 0;
    while (written < line.size()) {
        const auto n = write(fd, line.data() + written, line.size() - written);
        if (n > 0) {
            written += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            if (n == 0)
                errno = EIO;
            break;
        }
    }
    return written;
}

enum class Volume { Ready, Skip, Failed };

// 普通文件在持有期间独占加锁。FIFO 等流式输出不检查尾部，也不能回退。
Volume prepare_volume(int fd, const string& path, off_t& end) {
    struct stat info{};
    if (fstat(fd, &info) < 0)
        return Volume::Failed;
    end = -1;
    if (!S_ISREG(info.st_mode))
        return Volume::Ready;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0)
        return errno == EWOULDBLOCK ? Volume::Skip : Volume::Failed;
    end = lseek(fd, 0, SEEK_END);
    if (end < 0)
        return Volume::Failed;
    if (end == 0)
        return Volume::Ready;

    // 重启或日期回切也不能续写残行。只在打开非空普通文件时读取最后一个字节。
    const int reader = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (reader < 0)
        return errno == EACCES ? Volume::Skip : Volume::Failed;
    struct stat source{};
    char last = 0;
    const bool same = fstat(reader, &source) == 0 && info.st_dev == source.st_dev &&
                      info.st_ino == source.st_ino && source.st_size == end;
    const auto n = same ? pread(reader, &last, 1, end - 1) : 0;
    const int error = n < 0 ? errno : EIO;
    close(reader);
    if (n != 1) {
        errno = error;
        return Volume::Failed;
    }
    return last == '\n' ? Volume::Ready : Volume::Skip;
}

bool undo_partial(int fd, off_t start, size_t written) {
    // flock 是协作锁。文件长度或本次写入结束位置不符时，不动可能属于其他写入者的数据。
    struct stat info{};
    return start >= 0 && fstat(fd, &info) == 0 && info.st_nlink == 1 &&
           info.st_size >= start && static_cast<size_t>(info.st_size - start) == written &&
           lseek(fd, 0, SEEK_CUR) == info.st_size && ftruncate(fd, start) == 0;
}
}

struct Log::State {
    string directory;
    string filename;
    size_t line_limit;
    size_t max_lines;
    unique_ptr<BlockingQueue<Record>> queue;
    thread writer;

    // 异步模式启动后，只有消费者操作以下文件状态。
    int fd = -1;
    string day;
    size_t part = 0;
    size_t lines = 0;
    off_t end = -1;
    bool skip_volume = false;
    bool reported_failure = false;

    ~State() {
        if (writer.joinable()) {
            queue->close();
            writer.join();
        }
        if (fd >= 0)
            close(fd);
    }

    bool open_file(const string& date) {
        size_t next = date != day ? 0 : part + (lines >= max_lines || skip_volume);
        const string base = directory + date + "_" + filename;
        int replacement;
        off_t offset;
        for (;; ++next) {
            const string path = next ? base + "." + to_string(next) : base;
            replacement = open(path.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
            if (replacement < 0)
                break;
            const auto status = prepare_volume(replacement, path, offset);
            if (status == Volume::Ready)
                break;
            const int error = errno;
            close(replacement);
            replacement = -1;
            if (status == Volume::Failed) {
                errno = error;
                break;
            }
        }
        if (replacement < 0) {
            // 保留原文件和分卷号，下条记录再试。首次打开失败时使用标准错误流。
            if (!reported_failure)
                fprintf(stderr, "Log open failed (errno=%d), using %s\n", errno,
                        fd >= 0 ? "previous file" : "stderr");
            reported_failure = true;
            return false;
        }
        if (fd >= 0)
            close(fd);
        fd = replacement;
        end = offset;
        skip_volume = false;
        if (date != day || next != part)
            lines = 0;
        day = date;
        part = next;
        return true;
    }

    void append(const Record& record) {
        const bool ready = (fd >= 0 && record.day == day && lines < max_lines) ||
                           open_file(record.day);

        if (fd >= 0) {
            const size_t written = write_line(fd, record.line);
            if (written == record.line.size()) {
                if (end >= 0)
                    end += static_cast<off_t>(written);
                ++lines;
                if (ready)
                    reported_failure = false;
                return;
            }
            const int error = errno;
            const bool incomplete = written > 0 && !undo_partial(fd, end, written);
            // 已到文件大小上限时换卷。空卷连一条都装不下时避免反复新建空文件。
            skip_volume = incomplete || (error == EFBIG && end > 0);
            close(fd);
            fd = -1;
            if (!reported_failure || incomplete)
                fprintf(stderr, "Log write failed (errno=%d)%s, replaying full record to stderr\n",
                        error, incomplete ? ", partial record may remain in previous volume" : "");
            reported_failure = true;
        }
        write_line(STDERR_FILENO, record.line);
    }

    void consume() {
        Record record;
        while (queue->pop(record)) {
            if (record.barrier)
                record.barrier->set_value();
            else
                append(record);
        }
    }
};

Log* Log::get_instance() {
    static Log instance;
    return &instance;
}

Log::~Log() {
    shutdown();
}

bool Log::init(const char* filename, bool close_log, int buf_size, int max_lines, int max_queue_size) {
    lock_guard<mutex> lock(mutex_);
    if (state_)
        return false;
    last_waits_ = 0;
    if (close_log)
        return true;
    if (!filename || !*filename || buf_size < 64 || max_lines <= 0 || max_queue_size < 0)
        return false;

    Timestamp stamp;
    if (!stamp.read())
        return false;
    auto state = make_unique<State>();
    const string path(filename);
    const auto slash = path.rfind('/');
    if (slash != string::npos)
        state->directory = path.substr(0, slash + 1);
    state->filename = path.substr(state->directory.size());
    if (state->filename.empty())
        return false;

    state->line_limit = buf_size;
    state->max_lines = max_lines;
    state->open_file(stamp.day);
    if (max_queue_size > 0) {
        state->queue = make_unique<BlockingQueue<Record>>(max_queue_size);
        try {
            state->writer = thread(&State::consume, state.get());
        } catch (const system_error&) {
            state->queue.reset();
            fprintf(stderr, "Cannot start log writer, using synchronous logging\n");
        }
    }
    state_ = std::move(state);
    return true;
}

bool Log::write_log(int level, const char* format, ...) {
    lock_guard<mutex> lock(mutex_);
    Timestamp stamp;
    if (!state_ || !format || !stamp.read())
        return false;

    constexpr const char* levels[] = {"debug", "info", "warn", "error"};
    const auto label = levels[level >= 0 && level <= 3 ? level : 1];
    const auto& t = stamp.local;
    string line(state_->line_limit, '\0');
    const int n = snprintf(line.data(), line.size(), "%04d-%02d-%02d %02d:%02d:%02d.%06ld [%s]: ",
                           t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min,
                           t.tm_sec, static_cast<long>(stamp.now.tv_usec), label);
    if (n < 0 || static_cast<size_t>(n) >= line.size())
        return false;

    va_list args;
    va_start(args, format);
    const int length = vsnprintf(line.data() + n, line.size() - n, format, args);
    va_end(args);
    finish_line(line, n, length);

    Record record{stamp.day, std::move(line), nullptr};
    if (state_->queue)
        return state_->queue->wait_push(std::move(record));
    state_->append(record);
    return true;
}

void Log::flush() {
    lock_guard<mutex> lock(mutex_);
    if (!state_ || !state_->queue)
        return;
    auto barrier = make_unique<promise<void>>();
    auto done = barrier->get_future();
    if (state_->queue->wait_push({{}, {}, std::move(barrier)}))
        done.get();
}

void Log::shutdown() {
    lock_guard<mutex> lock(mutex_);
    if (!state_)
        return;
    if (state_->queue)
        last_waits_ = state_->queue->full_waits();
    state_.reset();
    if (last_waits_)
        fprintf(stderr, "Log queue full waits=%zu\n", last_waits_);
}

size_t Log::full_waits() const {
    lock_guard<mutex> lock(mutex_);
    return state_ && state_->queue ? state_->queue->full_waits() : last_waits_;
}
