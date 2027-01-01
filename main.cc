#include "config.h"
#include "server.h"

#include <cstdlib>
#include <iostream>

int main(int argc, char* argv[]) try {
    const Config config = Config::parse_arg(argc, argv);
    if (config.help) {
        std::cout << Config::usage();
        return 0;
    }
    Server server(config);
    server.event_listen();
    server.event_loop();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << std::endl;
    return EXIT_FAILURE;
}
