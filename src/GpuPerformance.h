#pragma once
#include <windows.h>

namespace gpu_performance {
inline bool enabled() {
    wchar_t option[2]{};
    return GetEnvironmentVariableW(L"SAGA_GPU_MAX_PERFORMANCE", option, 2) != 1 || option[0] != L'0';
}
// Requests the highest non-realtime GPU scheduling class for this process.
// Returns the class read back from Windows, or -1 if unsupported.
int prioritizeProcess() noexcept;
void ensureNvidiaProfile() noexcept;
}
