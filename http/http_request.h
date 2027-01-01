#ifndef HTTP_REQUEST_H
#define HTTP_REQUEST_H

#include <cstddef>
#include <string>
#include <string_view>

// 每次只解析一个 HTTP/1.1 请求。跨 recv 保存偏移量，不持有输入缓冲区的指针。
class HttpRequest {
public:
    static constexpr size_t MAX_HEADERS = 16 * 1024;
    static constexpr size_t MAX_BODY = 64 * 1024;
    enum class Result { Incomplete, Continue, Ready, Invalid, HeadersTooLarge, BodyTooLarge, ExpectationFailed };

    Result parse(std::string_view input);
    size_t size() const { return offset_ + content_length_; }
    bool keep_alive() const { return keep_alive_; }
    bool is_post() const { return post_; }
    const std::string& path() const { return path_; }
    bool credentials(std::string_view input, std::string& user, std::string& password) const;

private:
    bool parse_line(std::string_view line);
    Result parse_header(std::string_view line);

    size_t offset_ = 0;
    size_t scan_ = 0;
    size_t content_length_ = 0;
    bool headers_done_ = false;
    bool has_length_ = false;
    bool expect_continue_ = false;
    bool has_host_ = false;
    bool keep_alive_ = true;
    bool post_ = false;
    bool form_encoded_ = true;
    std::string path_;
};

#endif
