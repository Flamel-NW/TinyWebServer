#ifndef HTTP_CONNECTION_H
#define HTTP_CONNECTION_H

#include "http_request.h"

#include <atomic>
#include <sys/uio.h>
#include <string>

class UserStore;

// 进程只打开一次站点根目录，工作线程通过 openat 相对于该目录查找资源。
class DocumentRoot {
public:
    explicit DocumentRoot(const std::string& path);
    ~DocumentRoot();
    DocumentRoot(const DocumentRoot&) = delete;
    DocumentRoot& operator=(const DocumentRoot&) = delete;
    int fd() const { return fd_; }

private:
    int fd_;
};

class HttpConn {
public:
    // Process 表示上一次读取已带回下一条请求的数据，不再等待新的可读事件。
    // Finish 表示最后一个响应已完整交给内核，Close 表示直接回收。
    enum class Action { Read, Process, Write, Finish, Close };

    HttpConn() = default;
    ~HttpConn() { unmap(); }
    HttpConn(const HttpConn&) = delete;
    HttpConn& operator=(const HttpConn&) = delete;

    void init(int sockfd, const DocumentRoot& root, bool trig_mode, UserStore* users = nullptr);
    bool read_once(bool half_closed = false);
    Action process();
    // 事件循环代为续写时只做一次非阻塞写，剩余数据等待下一次可写通知。
    Action write(bool single_write = false);
    // 事件循环可在任务执行中请求关闭。仅在没有在途任务时查询待写字节。
    void stop_keep_alive() { close_after_response_ = true; }
    bool has_pending_write() const { return bytes_unsent_ != 0; }
    bool has_sent_response() const { return sent_response_; }
    bool rejected_early() const { return rejected_early_; }

private:
    Action do_request();
    Action serve_file(const std::string& path);
    Action error(int status, const char* reason);
    void make_header(int status, const char* reason, const char* type, size_t length);
    Action prepare_write();
    void unmap();

    UserStore* users_ = nullptr;
    int sockfd_ = -1;
    int root_fd_ = -1; // 借用，生命周期由 Server 保证
    bool trig_mode_ = false;
    bool eof_ = false;
    bool keep_alive_ = false;
    bool writing_continue_ = false;
    bool sent_response_ = false;
    bool rejected_early_ = false;
    std::atomic<bool> close_after_response_{false};

    HttpRequest request_;
    std::string input_;
    std::string response_;
    void* file_address_ = nullptr;
    size_t file_size_ = 0;
    iovec iv_[2]{};
    int iv_count_ = 0;
    size_t bytes_unsent_ = 0;
};

#endif
