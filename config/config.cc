#include "config.h"

#include <charconv>
#include <filesystem>
#include <getopt.h>
#include <stdexcept>
#include <string_view>

namespace {
int number(char option, std::string_view value, int min, int max) {
    int result = 0;
    const auto end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, result);
    if (parsed.ec != std::errc{} || parsed.ptr != end || result < min || result > max ||
        (max < 10 && value.size() != 1)) {
        throw std::invalid_argument(std::string("-") + option + " 需要范围内的整数 " +
                                    std::to_string(min) + "–" + std::to_string(max));
    }
    return result;
}
}

Config Config::parse_arg(int argc, char* argv[]) {
    Config config;
    constexpr option options[] = {
        {"help", no_argument, nullptr, 'h'},
        {"root", required_argument, nullptr, 'r'},
        {nullptr, 0, nullptr, 0}
    };
    optind = 0;
    opterr = 0;
    for (;;) {
        const int opt = getopt_long(argc, argv, "+:hp:w:m:o:c:t:l:a:r:", options, nullptr);
        if (opt == -1)
            break;
        switch (opt) {
            case 'h': config.help = true; break;
            case 'p': config.port = number('p', optarg, 1, 65535); break;
            case 'w': config.write_log = number('w', optarg, 0, 1); break;
            case 'm': config.trig_mode = number('m', optarg, 0, 3); break;
            case 'o': config.opt_linger = number('o', optarg, 0, 1); break;
            case 'c': config.conn_pool_size = number('c', optarg, 1, 1024); break;
            case 't': config.thread_pool_size = number('t', optarg, 1, 1024); break;
            case 'l': config.close_log = number('l', optarg, 0, 1); break;
            case 'a': config.actor_pattern = number('a', optarg, 0, 1); break;
            case 'r':
                if (!*optarg)
                    throw std::invalid_argument("-r 需要非空资源目录");
                config.root_dir = optarg;
                break;
            case ':':
                throw std::invalid_argument(std::string("-") + char(optopt) + " 缺少参数");
            default:
                throw std::invalid_argument("未知选项，请使用 --help 查看用法");
        }
    }
    if (optind != argc)
        throw std::invalid_argument("不接受位置参数，请使用 --help 查看用法");
    if (!config.help && config.root_dir.empty()) {
        const auto executable = std::filesystem::read_symlink("/proc/self/exe");
        config.root_dir = (executable.parent_path() / "root").string();
    }
    return config;
}

const char* Config::usage() {
    return R"(用法  TinyWebServer [选项]
  -p 端口      1–65535，默认 81
  -c 连接数    MySQL 连接池容量 1–1024，默认 8
  -t 线程数    工作线程数 1–1024，默认 8
  -a 模型      0 Proactor（默认），1 Reactor
  -m 触发模式  监听和连接分别为 0 LT/LT（默认），1 LT/ET，2 ET/LT，3 ET/ET
  -o 延迟关闭  0 直接关闭（默认），1 写完后非阻塞等待对端关闭，最长 1 秒
  -w 日志模式  0 同步（默认），1 异步
  -l 关闭日志  0 保留日志（默认），1 关闭日志
  -r, --root  静态资源目录，默认使用可执行文件旁的 root/
  -h, --help  显示帮助并退出
启动前设置 TWS_DB_USER 以及 TWS_DB_PASSWORD_FILE 或 TWS_DB_PASSWORD。
)";
}
