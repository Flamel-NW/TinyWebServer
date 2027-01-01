#include "user_store.h"

#include <iostream>

int main() try {
    ConnPool pool(2);
    UserStore users(pool);
    users.migrate_legacy();
    std::cout << "User migration completed. Verify counts and logins before retiring user_legacy.\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
