#ifndef CONFIG_H
#define CONFIG_H

#include <string>

struct Config {
    int port = 81;
    int conn_pool_size = 8;
    int thread_pool_size = 8;
    int trig_mode = 0;
    bool write_log = false;
    bool close_log = false;
    bool opt_linger = false;
    bool actor_pattern = false;
    bool help = false;
    std::string root_dir;

    static Config parse_arg(int argc, char* argv[]);
    static const char* usage();
};

#endif
