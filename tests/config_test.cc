#include "config.h"

#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
Config parse(std::vector<std::string> args) {
    args.insert(args.begin(), "TinyWebServer");
    std::vector<char*> argv;
    for (auto& arg : args)
        argv.push_back(arg.data());
    argv.push_back(nullptr);
    return Config::parse_arg(static_cast<int>(args.size()), argv.data());
}

void reject(const std::vector<std::string>& args) {
    try {
        parse(args);
    } catch (const std::invalid_argument&) {
        return;
    }
    throw std::runtime_error("未拒绝错误参数 " + args.front());
}
}

int main() try {
    const auto defaults = parse({});
    const auto root = std::filesystem::read_symlink("/proc/self/exe").parent_path() / "root";
    if (defaults.port != 81 || defaults.thread_pool_size != 8 || defaults.conn_pool_size != 8 ||
        defaults.trig_mode || defaults.actor_pattern || defaults.close_log || defaults.write_log ||
        defaults.opt_linger || defaults.root_dir != root)
        throw std::runtime_error("默认参数不匹配");

    auto high = parse({"-p", "65535", "-c", "1024", "-t", "1024", "-a", "1", "-m", "3",
                       "-l", "1", "-w", "1", "-o", "1", "--root", "my pages"});
    if (high.port != 65535 || high.conn_pool_size != 1024 || high.thread_pool_size != 1024 ||
        !high.actor_pattern || high.trig_mode != 3 || !high.close_log || !high.write_log ||
        !high.opt_linger || high.root_dir != "my pages")
        throw std::runtime_error("参数上界或路径解析失败");

    for (const std::string option : {"-p", "-c", "-t", "-a", "-m", "-w", "-o", "-l"}) {
        for (const char* value : {"", "-1", "x", "1x", " 1", "99999999999999"})
            reject({option, value});
        reject({option});
    }
    for (const char* option : {"-a", "-w", "-o", "-l"})
        reject({option, "2"});
    for (const char* option : {"-c", "-t"}) {
        reject({option, "0"});
        reject({option, "1025"});
    }
    reject({"-p", "0"});
    reject({"-p", "65536"});
    reject({"-m", "4"});
    reject({"-r", ""});
    reject({"--root"});
    reject({"--unknown"});
    reject({"stray"});
    if (parse({"-p", "1"}).port != 1 || !parse({"--help"}).help)
        throw std::runtime_error("最小端口或帮助参数解析失败");
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
