#include "config.h"
#include "server.h"

#include <cstdlib>
#include <iostream>
#include <pthread.h>
#include <signal.h>
#include <system_error>

int main(int argc, char* argv[]) try {
    const Config config = Config::parse_arg(argc, argv);
    if (config.help) {
        std::cout << Config::usage();
        return 0;
    }
    // 所有线程继承屏蔽字。事件循环退出后仍可能收到重复信号，直到进程退出都不解除屏蔽。
    sigset_t stop_signals;
    sigemptyset(&stop_signals);
    sigaddset(&stop_signals, SIGTERM);
    sigaddset(&stop_signals, SIGINT);
    const int err = pthread_sigmask(SIG_BLOCK, &stop_signals, nullptr);
    if (err)
        throw std::system_error(err, std::generic_category(), "pthread_sigmask");
    signal(SIGPIPE, SIG_IGN);
    Server server(config, stop_signals);
    server.event_listen();
    server.event_loop();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << std::endl;
    return EXIT_FAILURE;
}
