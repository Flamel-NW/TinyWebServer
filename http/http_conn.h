#ifndef HTTP_CONNECTION_H
#define HTTP_CONNECTION_H

#include "http_request.h"

#include <sys/uio.h>
#include <string>

class UserStore;

class HttpConn {
public:
    // Process 表示上一次读取已带回下一条请求的数据，不再等待新的可读事件。
    enum class Action { Read, Process, Write, Close };

    HttpConn() = default;
    ~HttpConn() { unmap(); }
    HttpConn(const HttpConn&) = delete;
    HttpConn& operator=(const HttpConn&) = delete;

    void init(int sockfd, const char* root_dir, bool trig_mode, UserStore* users = nullptr);
    bool read_once(bool half_closed = false);
    Action process();
    Action write();

private:
    Action do_request();
    Action serve_file(const std::string& path);
    Action error(int status, const char* reason);
    Action respond(int status, const char* reason, const char* type,
                   size_t length, const std::string& text = {});
    void unmap();

    UserStore* users_ = nullptr;
    int sockfd_ = -1;
    const char* root_dir_ = nullptr;
    bool trig_mode_ = false;
    bool eof_ = false;
    bool keep_alive_ = false;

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
