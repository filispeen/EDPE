#include "edpe_plugin_abi.h"

#include <cstdlib>
#include <iostream>

#define EDPE_CHECK(expr)                                                                         \
    do {                                                                                         \
        if (!(expr)) {                                                                           \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " #expr << '\n';         \
            std::abort();                                                                        \
        }                                                                                        \
    } while (false)

int main() {
    EdpePluginInfo valid{EDPE_PLUGIN_ABI_VERSION, "EDMP", "0.1.0"};
    EDPE_CHECK(edpe::ValidatePluginInfo(valid));

    EdpePluginInfo wrongAbi{EDPE_PLUGIN_ABI_VERSION + 1u, "EDMP", "0.1.0"};
    EDPE_CHECK(!edpe::ValidatePluginInfo(wrongAbi));

    EdpePluginInfo nullName{EDPE_PLUGIN_ABI_VERSION, nullptr, "0.1.0"};
    EDPE_CHECK(!edpe::ValidatePluginInfo(nullName));

    EdpePluginInfo emptyVer{EDPE_PLUGIN_ABI_VERSION, "EDMP", ""};
    EDPE_CHECK(!edpe::ValidatePluginInfo(emptyVer));

    std::cout << "[PASS] EDPE PluginHost ABI validation test\n";
    return 0;
}
