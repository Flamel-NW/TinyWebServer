#include "config.h"
#include "server.h"

#include <iostream>

int main(int argc, char* argv[]) try {
    Config::parse_arg(argc, argv);
    Server server(Config::port_, Config::close_log_, Config::write_log_,
        Config::conn_pool_size_, Config::thread_pool_size_,
        Config::opt_linger_, Config::trig_mode_, Config::actor_pattern_);
    server.event_listen();
    server.event_loop();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << std::endl;
    return EXIT_FAILURE;
}
