#include "../src/NvidiaAppProfile.h"
#include <iostream>

int wmain(int argc, wchar_t** argv) {
    const std::wstring action = argc > 1 ? argv[1] : L"";
    if (argc < 3 || (action != L"query" && action != L"set" && action != L"remove")) {
        std::cerr << "Usage: NvPowerProfile query|set|remove executable [backup_file]\n";
        return 2;
    }
    try {
        std::cout << nvidia_profile::configure(action, argv[2], argc > 3 ? argv[3] : L"") << '\n';
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
