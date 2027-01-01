#include "http_conn.h"

#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>

namespace {
using Result = HttpRequest::Result;
using Action = HttpConn::Action;
using std::string;

void check(bool ok, const char* message) {
    if (!ok)
        throw std::runtime_error(message);
}

string form_header(const string& path, size_t size) {
    return "POST " + path + " HTTP/1.1\r\nHost: localhost\r\n"
           "Content-Type: application/x-www-form-urlencoded; charset=UTF-8\r\n"
           "Content-Length: " + std::to_string(size) + "\r\n\r\n";
}

void test_parser() {
    const string body = "password=red%2Bblue%26green%3D&user=%E6%B5%8B%E8%AF%95+name";
    const string message = form_header("/2CGISQL.cgi?from=index", body.size()) + body;
    const string next = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
    for (size_t cut = 0; cut < message.size(); ++cut) {
        HttpRequest req;
        string input = message.substr(0, cut);
        check(req.parse(input) == Result::Incomplete, "分段请求过早完成");
        input.append(message, cut).append(next);
        check(req.parse(input) == Result::Ready, "分段请求未完成");
        check(req.size() == message.size() && req.keep_alive(), "请求长度或连接状态错误");
        check(req.is_post() && req.path() == "/2CGISQL.cgi", "路径与查询串未分离");
        string user, password;
        check(req.credentials(input, user, password), "表单字段解析失败");
        check(user == "测试 name" && password == "red+blue&green=", "表单解码错误");
    }

    HttpRequest req;
    for (size_t n = 1; n <= message.size(); ++n) {
        auto result = req.parse(std::string_view(message).substr(0, n));
        check(result == (n == message.size() ? Result::Ready : Result::Incomplete),
              "逐字节接收失败");
    }
    for (const string& invalid : {string("user=a&password="), string("user=a&password=b&password=c"),
                                  "user=a&password=" + string(101, 'x'),
                                  "user=" + string(101, 'x') + "&password=b"}) {
        HttpRequest form;
        string name, password;
        const auto input = form_header("/2CGISQL.cgi", invalid.size()) + invalid;
        check(form.parse(input) == Result::Ready && !form.credentials(input, name, password),
              "错误的账户表单未被拒绝");
    }
    const string prefix = "POST /5 HTTP/1.1\r\nHost: localhost\r\n";
    for (const string header : {"Content-Length: -1", "Content-Length: 1x",
                                "Content-Length: 0\r\nContent-Length: 1", "Missing-colon"}) {
        check(HttpRequest{}.parse(prefix + header + "\r\n\r\n") == Result::Invalid, "未识别错误头部");
    }
    check(HttpRequest{}.parse("GET / HTTP/1.1\n") == Result::Invalid, "未识别行结束错误");
    check(HttpRequest{}.parse(string(HttpRequest::MAX_HEADERS, 'a')) == Result::HeadersTooLarge,
          "超长头部未被拒绝");
    check(HttpRequest{}.parse(form_header("/5", HttpRequest::MAX_BODY + 1)) == Result::BodyTooLarge,
          "超长正文未被拒绝");
    string full = form_header("/5", HttpRequest::MAX_BODY) + string(HttpRequest::MAX_BODY, 'x');
    check(HttpRequest{}.parse(full) == Result::Ready, "上限内的正文应可读取");
}

string output;
unsigned write_calls;
}

// 仅在测试目标中替换 writev，强制连续头部短写、跨向量写入和暂时不可写。
extern "C" ssize_t __wrap_writev(int, const iovec* vectors, int count) {
    ++write_calls;
    if (write_calls % 4 == 0) {
        errno = EAGAIN;
        return -1;
    }
    size_t sent = 0;
    for (int i = 0; i < count && sent < 7; ++i) {
        const size_t n = std::min(7 - sent, vectors[i].iov_len);
        output.append(static_cast<const char*>(vectors[i].iov_base), n);
        sent += n;
    }
    return static_cast<ssize_t>(sent);
}

namespace {
void test_expect() {
    const string prefix = "POST /5 HTTP/1.1\r\nHost: localhost\r\nExpect: 100-continue\r\n";
    const string headers = prefix + "Content-Length: 10\r\n\r\n";
    HttpRequest req;
    for (size_t i = 1; i < headers.size(); ++i)
        check(req.parse(std::string_view(headers).substr(0, i)) == Result::Incomplete,
              "在头部完整前发送了 100");
    check(req.parse(headers) == Result::Continue && req.parse(headers) == Result::Incomplete,
          "等待正文时应只发送一次 100");
    check(req.parse(headers + "view=photo") == Result::Ready, "100 后丢失正文边界");
    check(HttpRequest{}.parse(prefix + "Content-Length: 0\r\n\r\n") == Result::Ready,
          "空正文不应发送 100");
    check(HttpRequest{}.parse(prefix + "Content-Length: 65537\r\n\r\n") == Result::BodyTooLarge,
          "超限正文不应发送 100");
    check(HttpRequest{}.parse(prefix + "Expect: other\r\n\r\n") == Result::ExpectationFailed,
          "不支持的期望应被拒绝");
}

enum class Page { Picture, Icon, Home };

void test_connection(bool et, Page target, bool expect = false) {
    DocumentRoot root("root");
    const char* path = target == Page::Icon ? "root/favicon.ico" :
                       target == Page::Home ? "root/judge.html" : "root/picture.html";
    std::ifstream file(path, std::ios::binary);
    check(file.good(), "无法读取测试页面");
    string page((std::istreambuf_iterator<char>(file)), {});
    check(!page.empty(), "测试页面为空");
    const string body = target == Page::Picture ? "view=photo" : "";
    string headers = target == Page::Picture ? form_header("/5", body.size()) :
                     target == Page::Home ? "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n" :
                                            "GET /favicon.ico HTTP/1.1\r\nHost: localhost\r\n\r\n";
    if (expect)
        headers.insert(headers.size() - 2, "Expect: 100-continue\r\n");
    const string mime = target == Page::Icon ? "image/x-icon" : "text/html; charset=utf-8";
    for (size_t cut = 0; cut <= body.size(); ++cut) {
        int fd[2];
        check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fd) == 0, "socketpair 失败");
        HttpConn conn;
        conn.init(fd[0], root, et);
        auto feed = [&](const string& part) {
            check(send(fd[1], part.data(), part.size(), 0) == static_cast<ssize_t>(part.size()),
                  "套接字发送失败");
            check(conn.read_once(), "读取失败");
            return conn.process();
        };
        Action action = feed(headers + body.substr(0, cut));
        if (expect && !cut) {
            output.clear();
            write_calls = 0;
            check(action == Action::Write && conn.write() == Action::Write && write_calls == 4,
                  "中间响应短写或 EAGAIN 未保留进度");
            check(conn.write() == Action::Read && output == "HTTP/1.1 100 Continue\r\n\r\n",
                  "100 响应不完整或未返回读状态");
            action = conn.process();
        }
        if (cut < body.size()) {
            check(action == Action::Read, "正文未收齐时应继续等待");
            action = feed(body.substr(cut));
        }
        check(action == Action::Write, "完整请求未切换写事件");
        output.clear();
        write_calls = 0;
        while (action == Action::Write && write_calls < page.size() + 256)
            action = conn.write();
        check(action == Action::Read && write_calls > 4, "短写或重挂失败");
        check(output == "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(page.size()) +
                        "\r\nContent-Type: " + mime + "\r\nConnection: keep-alive\r\n\r\n" + page,
              "短写后响应头或正文不一致");
        close(fd[0]);
        close(fd[1]);
    }
}
}

int main(int argc, char** argv) try {
    if (argc == 2 && string(argv[1]) == "parser")
        test_parser();
    else if (argc == 2 && string(argv[1]) == "home") {
        for (bool et : {false, true})
            test_connection(et, Page::Home);
    } else if (argc == 2 && string(argv[1]) == "expect") {
        test_expect();
        for (bool et : {false, true})
            test_connection(et, Page::Picture, true);
    } else if (argc == 2 && string(argv[1]) == "io") {
        for (bool et : {false, true}) {
            test_connection(et, Page::Picture);
            test_connection(et, Page::Icon);
        }
    } else {
        return 1;
    }
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
