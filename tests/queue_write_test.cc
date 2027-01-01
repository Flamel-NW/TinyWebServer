#include "config.h"
#include "server.h"

#include <pthread.h>

// 与正式服务共享事件循环，缩小队列以便用少量连接稳定触发拒绝。
int main(int argc, char** argv) {
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGTERM);
    if (pthread_sigmask(SIG_BLOCK, &signals, nullptr))
        return 1;
    Server server(Config::parse_arg(argc, argv), signals, 1);
    server.event_listen();
    server.event_loop();
}
