#include "http_request.h"

#include <algorithm>
#include <charconv>
#include <strings.h>

using namespace std;

namespace {
string_view trim(string_view value) {
    const auto start = value.find_first_not_of(" \t");
    if (start == string_view::npos)
        return {};
    return value.substr(start, value.find_last_not_of(" \t") - start + 1);
}

bool equals_ci(string_view a, string_view b) {
    return a.size() == b.size() && strncasecmp(a.data(), b.data(), a.size()) == 0;
}

int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// 路径中的 + 是字面字符，只有表单的 + 表示空格。
bool decode(string_view raw, bool form, string& out, size_t limit = string::npos) {
    out.clear();
    for (size_t i = 0; i < raw.size(); ++i) {
        unsigned char ch = raw[i];
        if (ch == '%') {
            if (i + 2 >= raw.size())
                return false;
            int high = hex_value(raw[i + 1]);
            int low = hex_value(raw[i + 2]);
            if (high < 0 || low < 0)
                return false;
            ch = static_cast<unsigned char>(high * 16 + low);
            i += 2;
        } else if (form && ch == '+') {
            ch = ' ';
        }
        if (ch < 0x20 || ch == 0x7f || out.size() == limit)
            return false;
        out.push_back(static_cast<char>(ch));
    }
    return true;
}
}

HttpRequest::Result HttpRequest::parse(string_view input) {
    while (!headers_done_) {
        const size_t end = input.find_first_of("\r\n", scan_);
        if (end == string_view::npos || end + 1 == input.size()) {
            if (end != string_view::npos && input[end] != '\r')
                return Result::Invalid;
            scan_ = end == string_view::npos ? input.size() : end;
            return input.size() >= MAX_HEADERS ? Result::HeadersTooLarge : Result::Incomplete;
        }
        if (end + 2 > MAX_HEADERS)
            return Result::HeadersTooLarge;
        if (input[end] != '\r' || input[end + 1] != '\n')
            return Result::Invalid;

        string_view line = input.substr(offset_, end - offset_);
        if (any_of(line.begin(), line.end(), [](unsigned char c) {
                return (c < 0x20 && c != '\t') || c == 0x7f;
            }))
            return Result::Invalid;
        if (offset_ == 0) {
            if (!parse_line(line))
                return Result::Invalid;
        } else if (line.empty()) {
            if (!has_host_)
                return Result::Invalid;
            headers_done_ = true;
        } else {
            Result result = parse_header(line);
            if (result != Result::Ready)
                return result;
        }
        offset_ = scan_ = end + 2;
    }

    // 空行之后固定正文起点。分段到达的正文不参与行扫描。
    return input.size() >= size() ? Result::Ready : Result::Incomplete;
}

bool HttpRequest::parse_line(string_view line) {
    const auto space = line.find(' ');
    if (space == string_view::npos)
        return false;
    const auto method = line.substr(0, space);
    post_ = method == "POST";
    if (!post_ && method != "GET")
        return false;

    line.remove_prefix(space + 1);
    const auto sep = line.find(' ');
    if (sep == string_view::npos || line.substr(sep + 1) != "HTTP/1.1")
        return false;
    auto target = line.substr(0, sep);
    if (target.find_first_of("\t#") != string_view::npos)
        return false;
    // 保留对绝对 URI 的支持，先去掉查询串，再解码路径。
    target = target.substr(0, target.find('?'));
    if (equals_ci(target.substr(0, 7), "http://") || equals_ci(target.substr(0, 8), "https://")) {
        target.remove_prefix(target.find("://") + 3);
        if (target.empty() || target.front() == '/')
            return false;
        const auto slash = target.find('/');
        target = slash == string_view::npos ? string_view("/") : target.substr(slash);
    }
    return !target.empty() && target.front() == '/' && decode(target, false, path_);
}

HttpRequest::Result HttpRequest::parse_header(string_view line) {
    const auto colon = line.find(':');
    if (colon == 0 || colon == string_view::npos)
        return Result::Invalid;
    const auto name = line.substr(0, colon);
    if (name.find_first_of(" \t") != string_view::npos)
        return Result::Invalid;
    auto value = trim(line.substr(colon + 1));
    if (equals_ci(name, "Host")) {
        if (has_host_ || value.empty())
            return Result::Invalid;
        has_host_ = true;
    } else if (equals_ci(name, "Content-Length")) {
        if (has_length_ || value.empty())
            return Result::Invalid;
        const char* end = value.data() + value.size();
        auto parsed = from_chars(value.data(), end, content_length_);
        if (parsed.ec != errc{} || parsed.ptr != end)
            return Result::Invalid;
        if (content_length_ > MAX_BODY)
            return Result::BodyTooLarge;
        has_length_ = true;
    } else if (equals_ci(name, "Transfer-Encoding")) {
        // 本服务器只接受已知长度的请求体，避免误判下一条请求的起点。
        return Result::Invalid;
    } else if (equals_ci(name, "Connection")) {
        while (!value.empty()) {
            const auto comma = value.find(',');
            if (equals_ci(trim(value.substr(0, comma)), "close"))
                keep_alive_ = false;
            if (comma == string_view::npos)
                break;
            value.remove_prefix(comma + 1);
        }
    } else if (equals_ci(name, "Content-Type")) {
        form_encoded_ = equals_ci(trim(value.substr(0, value.find(';'))),
                                  "application/x-www-form-urlencoded");
    }
    return Result::Ready;
}

bool HttpRequest::credentials(string_view input, string& user, string& password) const {
    if (!form_encoded_ || !headers_done_ || input.size() < size())
        return false;

    user.clear();
    password.clear();
    auto body = input.substr(offset_, content_length_);
    while (!body.empty()) {
        const auto amp = body.find('&');
        const auto field = body.substr(0, amp);
        const auto eq = field.find('=');
        string key, ignored;
        if (eq == string_view::npos || !decode(field.substr(0, eq), true, key))
            return false;
        auto raw = field.substr(eq + 1);
        if (key == "user" || key == "password") {
            string& dest = key == "user" ? user : password;
            if (!dest.empty() || raw.empty())
                return false;
            // 直接解码到目标缓冲区，避免密码经过额外副本或扩容。
            dest.reserve(min<size_t>(raw.size(), 100));
            if (!decode(raw, true, dest, 100))
                return false;
        } else if (!decode(raw, true, ignored)) {
            return false;
        }
        if (amp == string_view::npos)
            break;
        body.remove_prefix(amp + 1);
    }
    return !user.empty() && !password.empty();
}
