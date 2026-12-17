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

namespace {

void DummyText(const char*) {}
void DummySep() {}
void DummySameLine() {}
bool DummyButton(const char*) { return false; }
bool DummyCheckbox(const char*, bool*) { return false; }
bool DummySliderFloat(const char*, float*, float, float, const char*) { return false; }
bool DummyCombo(const char*, int*, const char* const*, int) { return false; }
void DummyBeginDisabled(bool) {}
void DummyEndDisabled() {}

}  // namespace

int main() {
    EdpePluginInfo valid{EDPE_PLUGIN_ABI_VERSION, "EDMP", "0.1.0"};
    EDPE_CHECK(edpe::ValidatePluginInfo(valid));

    EdpePluginInfo wrongAbi{EDPE_PLUGIN_ABI_VERSION + 1u, "EDMP", "0.1.0"};
    EDPE_CHECK(!edpe::ValidatePluginInfo(wrongAbi));

    EdpePluginInfo nullName{EDPE_PLUGIN_ABI_VERSION, nullptr, "0.1.0"};
    EDPE_CHECK(!edpe::ValidatePluginInfo(nullName));

    EdpePluginInfo emptyVer{EDPE_PLUGIN_ABI_VERSION, "EDMP", ""};
    EDPE_CHECK(!edpe::ValidatePluginInfo(emptyVer));

    EdpeUiApi validUi{
        EDPE_UI_API_VERSION, &DummyText, &DummyText, &DummySep, &DummySameLine,
        &DummyButton, &DummyCheckbox, &DummySliderFloat, &DummyCombo, nullptr, nullptr,
    };
    EDPE_CHECK(edpe::ValidateUiApi(&validUi));
    EDPE_CHECK(!edpe::ValidateUiApi(nullptr));

    EdpeUiApi validUiV2{
        EDPE_UI_API_VERSION_V2, &DummyText, &DummyText, &DummySep, &DummySameLine,
        &DummyButton, &DummyCheckbox, &DummySliderFloat, &DummyCombo,
        &DummyBeginDisabled, &DummyEndDisabled,
    };
    EDPE_CHECK(edpe::ValidateUiApi(&validUiV2));

    EdpeUiApi badV2NullFn = validUiV2;
    badV2NullFn.beginDisabled = nullptr;
    EDPE_CHECK(!edpe::ValidateUiApi(&badV2NullFn));

    EdpeUiApi badVersionUi = validUiV2;
    badVersionUi.uiAbiVersion = EDPE_UI_API_VERSION_V2 + 1u;
    EDPE_CHECK(!edpe::ValidateUiApi(&badVersionUi));

    EdpeUiApi nullFnUi = validUi;
    nullFnUi.checkbox = nullptr;
    EDPE_CHECK(!edpe::ValidateUiApi(&nullFnUi));

    std::cout << "[PASS] EDPE PluginHost ABI + UiApi validation test\n";
    return 0;
}