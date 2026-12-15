#include "edpe_plugin_abi.h"

#include <cassert>
#include <iostream>

int main() {
    EdpePluginInfo valid{EDPE_PLUGIN_ABI_VERSION, "EDMP", "0.1.0"};
    assert(edpe::ValidatePluginInfo(valid));

    EdpePluginInfo wrongAbi{EDPE_PLUGIN_ABI_VERSION + 1u, "EDMP", "0.1.0"};
    assert(!edpe::ValidatePluginInfo(wrongAbi));

    EdpePluginInfo nullName{EDPE_PLUGIN_ABI_VERSION, nullptr, "0.1.0"};
    assert(!edpe::ValidatePluginInfo(nullName));

    EdpePluginInfo emptyVer{EDPE_PLUGIN_ABI_VERSION, "EDMP", ""};
    assert(!edpe::ValidatePluginInfo(emptyVer));

    std::cout << "[PASS] EDPE PluginHost ABI validation test\n";
    return 0;
}
