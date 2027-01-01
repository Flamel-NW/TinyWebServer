#include "http_conn.h"
#include "log.h"
#include "user_store.h"

#include <sodium.h>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <strings.h>
#include <string_view>
#include <system_error>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unordered_map>
#include <unistd.h>

using namespace std;

namespace {
constexpr size_t small_file_limit = 4096;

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
    Resource() = default;
    ~Resource() { if (fd_ >= 0) close(fd_); }
    Resource(const Resource&) = delete;
    Resource& operator=(const Resource&) = delete;

    int fd() const { return fd_; }

    int lookup(int root_fd, const string& path) {
        size_t pos = 1; // 跳过起始的 /
        for (;;) {
            const auto slash = path.find('/', pos);
            const auto part = string_view(path).substr(pos, slash - pos);
            if (part.empty() || part == "." || part == "..")
                return EACCES;
            int flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
            if (slash != string::npos)
                flags |= O_DIRECTORY;
            const int parent = fd_ >= 0 ? fd_ : root_fd;
            const int next = slash == string::npos ? openat(parent, path.c_str() + pos, flags)
                                                   : openat(parent, string(part).c_str(), flags);
            if (next < 0)
                return errno;
            if (fd_ >= 0)
                close(fd_);
            fd_ = next;
            if (slash == string::npos)
                return 0;
            pos = slash + 1;
        }
    }

private:
    int fd_ = -1;
};
}

DocumentRoot::DocumentRoot(const string& path)
    : fd_(open(path.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC)) {
    if (fd_ < 0)
        throw system_error(errno, generic_category(), "无法打开静态资源目录 " + path);
}

DocumentRoot::~DocumentRoot() {
    close(fd_);
}

void HttpConn::init(int sockfd, const DocumentRoot& root, bool trig_mode, UserStore* users) {
    users_ = users;
    sockfd_ = sockfd;
    root_fd_ = root.fd();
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
    // 请求尚未完整读入就拒绝时，直接关闭可能连上一条响应也一起复位。
    auto reject = [this](int status, const char* reason) {
        rejected_early_ = !eof_;
        return error(status, reason);
    };
    // 无法确定请求边界时不能继续复用连接。
    keep_alive_ = false;
    switch (result) {
        case HttpRequest::Result::Incomplete:
            return eof_ ? error(400, "Bad Request") : Action::Read;
        case HttpRequest::Result::Continue:
            if (eof_)
                return error(400, "Bad Request");
            response_ = "HTTP/1.1 100 Continue\r\n\r\n";
            writing_continue_ = true;
            return prepare_write();
        case HttpRequest::Result::ExpectationFailed:
            return reject(417, "Expectation Failed");
        case HttpRequest::Result::Invalid:
            return reject(400, "Bad Request");
        case HttpRequest::Result::HeadersTooLarge:
            return reject(431, "Request Header Fields Too Large");
        case HttpRequest::Result::BodyTooLarge:
            return reject(413, "Payload Too Large");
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
    Resource file;
    switch (file.lookup(root_fd_, path)) {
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
    make_header(200, "OK", content_type(path), size);
    // 小页面直接读入可复用的响应缓冲区，省去每次请求的 mmap/munmap。
    if (size <= small_file_limit) {
        size_t offset = response_.size();
        response_.resize(offset + size);
        while (offset < response_.size()) {
            const auto n = read(file.fd(), response_.data() + offset, response_.size() - offset);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                return error(500, "Internal Server Error");
            offset += static_cast<size_t>(n);
        }
    } else {
        void* addr = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, file.fd(), 0);
        if (addr == MAP_FAILED)
            return error(500, "Internal Server Error");
        file_address_ = addr;
        file_size_ = size;
    }
    return prepare_write();
}

HttpConn::Action HttpConn::error(int status, const char* reason) {
    const string text = to_string(status) + " " + reason + "\n";
    make_header(status, reason, "text/plain; charset=utf-8", text.size());
    response_.append(text);
    return prepare_write();
}

void HttpConn::make_header(int status, const char* reason, const char* type, size_t length) {
    if (close_after_response_)
        keep_alive_ = false;
    response_.clear();
    response_.reserve(160 + (length <= small_file_limit ? length : 0));
    response_.append("HTTP/1.1 ").append(to_string(status)).append(" ").append(reason);
    response_.append("\r\nContent-Length: ").append(to_string(length));
    response_.append("\r\nContent-Type: ").append(type);
    response_.append("\r\nConnection: ").append(keep_alive_ ? "keep-alive" : "close").append("\r\n\r\n");
}

HttpConn::Action HttpConn::prepare_write() {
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

HttpConn::Action HttpConn::write(bool single_write) {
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
        if (single_write && bytes_unsent_)
            return Action::Write;
    }

    if (writing_continue_) {
        // 中间响应也可能短写。全部写完后保留当前请求、正文偏移和输入缓冲区。
        writing_continue_ = false;
        return Action::Read;
    }
    sent_response_ = true;
    unmap();
    if (!keep_alive_)
        return Action::Finish;

    input_.erase(0, request_.size());
    request_ = HttpRequest{};
    return input_.empty() ? Action::Read : Action::Process;
}
