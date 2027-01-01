#include "http_conn.h"
#include "log.h"
#include "user_store.h"

#include <sodium.h>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <strings.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unordered_map>
#include <unistd.h>

using namespace std;

namespace {
struct FormPassword {
    string value;
    ~FormPassword() { sodium_memzero(value.data(), value.size()); }
};

const char* content_type(const string& path) {
    const auto dot = path.rfind('.');
    if (dot != string::npos) {
        const char* ext = path.c_str() + dot;
        static constexpr struct { const char* ext; const char* mime; } types[] = {
            {".html", "text/html; charset=utf-8"}, {".htm", "text/html; charset=utf-8"},
            {".css", "text/css; charset=utf-8"}, {".js", "text/javascript; charset=utf-8"},
            {".txt", "text/plain; charset=utf-8"}, {".json", "application/json"},
            {".jpg", "image/jpeg"}, {".jpeg", "image/jpeg"}, {".png", "image/png"},
            {".gif", "image/gif"}, {".ico", "image/x-icon"}, {".mp4", "video/mp4"}
        };
        for (const auto& entry : types)
            if (strcasecmp(ext, entry.ext) == 0)
                return entry.mime;
    }
    return "application/octet-stream";
}

// 只相对于已打开的目录逐级查找，检查与映射使用同一个文件描述符。
class Resource {
public:
    explicit Resource(const char* root) : fd_(open(root, O_DIRECTORY | O_RDONLY | O_CLOEXEC)) {}
    ~Resource() { if (fd_ >= 0) close(fd_); }
    Resource(const Resource&) = delete;
    Resource& operator=(const Resource&) = delete;

    int fd() const { return fd_; }

    int lookup(const string& path) {
        if (fd_ < 0)
            return EIO;
        size_t pos = 1; // 跳过起始的 /
        for (;;) {
            const auto slash = path.find('/', pos);
            const auto part = path.substr(pos, slash - pos);
            if (part.empty() || part == "." || part == "..")
                return EACCES;
            int flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
            if (slash != string::npos)
                flags |= O_DIRECTORY;
            int next = openat(fd_, part.c_str(), flags);
            if (next < 0)
                return errno;
            close(fd_);
            fd_ = next;
            if (slash == string::npos)
                return 0;
            pos = slash + 1;
        }
    }

private:
    int fd_;
};
}

void HttpConn::init(int sockfd, const char* root_dir, bool trig_mode, UserStore* users) {
    users_ = users;
    sockfd_ = sockfd;
    root_dir_ = root_dir;
    trig_mode_ = trig_mode;
}

bool HttpConn::read_once(bool half_closed) {
    constexpr size_t limit = HttpRequest::MAX_HEADERS + HttpRequest::MAX_BODY;
    char buf[4096];
    while (input_.size() < limit) {
        const auto count = recv(sockfd_, buf, min(sizeof(buf), limit - input_.size()), 0);
        if (count > 0) {
            input_.append(buf, static_cast<size_t>(count));
            if (!trig_mode_ && !half_closed)
                break;
        } else if (count == 0) {
            eof_ = true;
            break;
        } else if (errno != EINTR) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            return false;
        }
    }
    return !eof_ || !input_.empty();
}

HttpConn::Action HttpConn::process() {
    const auto result = request_.parse(input_);
    // 无法确定请求边界时不能继续复用连接。
    keep_alive_ = false;
    switch (result) {
        case HttpRequest::Result::Incomplete:
            return eof_ ? error(400, "Bad Request") : Action::Read;
        case HttpRequest::Result::Invalid:
            return error(400, "Bad Request");
        case HttpRequest::Result::HeadersTooLarge:
            return error(431, "Request Header Fields Too Large");
        case HttpRequest::Result::BodyTooLarge:
            return error(413, "Payload Too Large");
        case HttpRequest::Result::Ready:
            keep_alive_ = request_.keep_alive() && (!eof_ || input_.size() > request_.size());
            return do_request();
    }
    return Action::Close;
}

HttpConn::Action HttpConn::do_request() {
    const string& path = request_.path();
    if (request_.is_post() && (path == "/2CGISQL.cgi" || path == "/3CGISQL.cgi")) {
        string name;
        FormPassword password;
        const bool valid = request_.credentials(input_, name, password.value);
        // 只清理本次请求，保留同一次读取中的后续请求。
        sodium_memzero(input_.data(), request_.size());
        if (!valid)
            return error(400, "Bad Request");
        if (!users_)
            return error(503, "Service Unavailable");
        const bool registering = path == "/3CGISQL.cgi";
        using Result = UserStore::Result;
        const auto result = registering ? users_->register_user(name, password.value)
                                        : users_->login(name, password.value);
        if (result == Result::Unavailable || result == Result::Error) {
            LOG_ERROR("Account operation=%s result=%s", registering ? "register" : "login",
                      result == Result::Unavailable ? "unavailable" : "error");
            return result == Result::Unavailable ? error(503, "Service Unavailable")
                                                 : error(500, "Internal Server Error");
        }
        if (registering)
            return serve_file(result == Result::Success ? "/log.html" : "/registerError.html");
        return serve_file(result == Result::Success ? "/welcome.html" : "/logError.html");
    }

    // 页面表单使用 POST，保留以 GET 访问这些导航页的行为。
    static const unordered_map<string, string> pages = {
        {"/", "/judge.html"}, {"/0", "/register.html"}, {"/1", "/log.html"},
        {"/5", "/picture.html"}, {"/6", "/video.html"}, {"/7", "/fans.html"}
    };
    const auto page = pages.find(path);
    if (page != pages.end())
        return serve_file(page->second);
    if (request_.is_post())
        return error(404, "Not Found");
    return serve_file(path);
}

HttpConn::Action HttpConn::serve_file(const string& path) {
    Resource file(root_dir_);
    switch (file.lookup(path)) {
        case 0:
            break;
        case ENOENT:
        case ENOTDIR:
            return error(404, "Not Found");
        case EACCES:
        case EPERM:
        case ELOOP:
            return error(403, "Forbidden");
        case ENAMETOOLONG:
            return error(400, "Bad Request");
        default:
            return error(500, "Internal Server Error");
    }

    struct stat info{};
    if (fstat(file.fd(), &info) < 0)
        return error(500, "Internal Server Error");
    if (!S_ISREG(info.st_mode) || !(info.st_mode & S_IROTH))
        return error(403, "Forbidden");
    if (info.st_size < 0 || static_cast<uintmax_t>(info.st_size) > numeric_limits<size_t>::max())
        return error(500, "Internal Server Error");

    const auto size = static_cast<size_t>(info.st_size);
    if (size > 0) {
        void* addr = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, file.fd(), 0);
        if (addr == MAP_FAILED)
            return error(500, "Internal Server Error");
        file_address_ = addr;
        file_size_ = size;
    }
    return respond(200, "OK", content_type(path), size);
}

HttpConn::Action HttpConn::error(int status, const char* reason) {
    const string text = to_string(status) + " " + reason + "\n";
    return respond(status, reason, "text/plain; charset=utf-8", text.size(), text);
}

HttpConn::Action HttpConn::respond(int status, const char* reason, const char* type,
                                   size_t length, const string& text) {
    response_ = "HTTP/1.1 " + to_string(status) + " " + reason +
                "\r\nContent-Length: " + to_string(length) +
                "\r\nContent-Type: " + type +
                "\r\nConnection: " + (keep_alive_ ? "keep-alive" : "close") + "\r\n\r\n" + text;

    iv_[0] = {response_.data(), response_.size()};
    iv_[1] = {file_address_, file_size_};
    iv_count_ = file_size_ ? 2 : 1;
    bytes_unsent_ = response_.size() + file_size_;
    return Action::Write;
}

void HttpConn::unmap() {
    if (file_address_) {
        munmap(file_address_, file_size_);
        file_address_ = nullptr;
        file_size_ = 0;
    }
}

HttpConn::Action HttpConn::write() {
    while (bytes_unsent_ > 0) {
        ssize_t written = writev(sockfd_, iv_, iv_count_);
        if (written < 0 && errno == EINTR)
            continue;
        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return Action::Write;
        if (written <= 0)
            return Action::Close;

        // 仅消费本次写出的部分，下一次可写事件继续使用剩余向量。
        bytes_unsent_ -= written;
        for (int i = 0; i < iv_count_ && written > 0; ++i) {
            size_t n = min(iv_[i].iov_len, static_cast<size_t>(written));
            iv_[i].iov_base = static_cast<char*>(iv_[i].iov_base) + n;
            iv_[i].iov_len -= n;
            written -= n;
        }
    }

    unmap();
    if (!keep_alive_)
        return Action::Close;

    input_.erase(0, request_.size());
    request_ = HttpRequest{};
    return input_.empty() ? Action::Read : Action::Process;
}
