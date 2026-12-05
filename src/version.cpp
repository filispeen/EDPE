#include "config.h"

namespace edpe {

#ifndef EDPE_VERSION
#define EDPE_VERSION "dev"
#endif

#ifndef EDPE_GIT_HASH
#define EDPE_GIT_HASH "unknown"
#endif

#if defined(_DEBUG)
#define EDPE_BUILD_CONFIG_STR "Debug"
#else
#define EDPE_BUILD_CONFIG_STR "Release"
#endif

const char* const kVersion = EDPE_VERSION;
const char* const kGitHash = EDPE_GIT_HASH;
const char* const kBuildConfig = EDPE_BUILD_CONFIG_STR;

const char* const kEnabledSdks =
#if defined(EDPE_ENABLE_NGX) || defined(EDPE_ENABLE_FSR) || defined(EDPE_ENABLE_FFX_FSR4) || defined(EDPE_ENABLE_FFX_FG) || defined(EDPE_ENABLE_STREAMLINE)
    ""
#if defined(EDPE_ENABLE_NGX)
    "NGX"
#define EDPE_SDK_SEP_1 1
#endif
#if defined(EDPE_ENABLE_FSR)
#ifdef EDPE_SDK_SEP_1
    ", "
#endif
    "FSR"
#define EDPE_SDK_SEP_2 1
#endif
#if defined(EDPE_ENABLE_FFX_FSR4)
#if defined(EDPE_SDK_SEP_1) || defined(EDPE_SDK_SEP_2)
    ", "
#endif
    "FSR4"
#define EDPE_SDK_SEP_3 1
#endif
#if defined(EDPE_ENABLE_FFX_FG)
#if defined(EDPE_SDK_SEP_1) || defined(EDPE_SDK_SEP_2) || defined(EDPE_SDK_SEP_3)
    ", "
#endif
    "FFX_FG"
#define EDPE_SDK_SEP_4 1
#endif
#if defined(EDPE_ENABLE_STREAMLINE)
#if defined(EDPE_SDK_SEP_1) || defined(EDPE_SDK_SEP_2) || defined(EDPE_SDK_SEP_3) || defined(EDPE_SDK_SEP_4)
    ", "
#endif
    "Streamline"
#endif
#undef EDPE_SDK_SEP_1
#undef EDPE_SDK_SEP_2
#undef EDPE_SDK_SEP_3
#undef EDPE_SDK_SEP_4
#else
    "None"
#endif
    ;

} // namespace edpe
