#include "user_store.h"

#include <iostream>
#include <string_view>

int main(int argc, char** argv) try {
    using Source = UserStore::LegacySource;
    constexpr auto usage = "Usage: migrate_users --source form|raw\n"
                           "  form  URL-encoded values from the legacy web form\n"
                           "  raw   original, unencoded values\n";
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        std::cout << usage;
        return 0;
    }
    if (argc != 3 || std::string_view(argv[1]) != "--source" ||
        (std::string_view(argv[2]) != "form" && std::string_view(argv[2]) != "raw")) {
        std::cerr << usage;
        return 1;
    }
    ConnPool pool(2);
    UserStore users(pool);
    users.migrate_legacy(std::string_view(argv[2]) == "form" ? Source::Form : Source::Raw);
    std::cout << "User migration completed. Verify counts and logins before retiring user_legacy.\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
