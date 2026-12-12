#include "GpuPerformance.h"
#include "RuntimeLog.h"
#if __has_include(<nvapi.h>) && __has_include(<NvApiDriverSettings.h>)
#include "NvidiaAppProfile.h"

void gpu_performance::ensureNvidiaProfile() noexcept {
    if (!enabled()) return;
    try {
        wchar_t path[32768]{}, local[32768]{};
        const auto n = GetModuleFileNameW(nullptr, path, _countof(path));
        const auto m = GetEnvironmentVariableW(L"LOCALAPPDATA", local, _countof(local));
        if (!n || n >= _countof(path) || !m || m >= _countof(local)) return;
        const auto name = std::filesystem::path(path).filename();
        // Driver profiles match by basename. Never claim an unrelated
        // executable if a user has renamed a copy of the application.
        if (name != L"圣人双机服务端.exe") return;
        const auto backup = std::filesystem::path(local) / L"Saga" / L"BeforeGpuProfile.txt";
        const auto status = nvidia_profile::configure(L"ensure", name, backup);
        runtime_log::write("[GPU] %s", status.c_str());
    } catch (const std::exception& e) {
        // Missing NVIDIA driver, external profile or denied access must
        // not break NCNN, DirectML or the application's CPU fallback.
        runtime_log::write("[GPU] Retaining current driver settings: %s", e.what());
    }
}
#else
void gpu_performance::ensureNvidiaProfile() noexcept {
    runtime_log::write("[GPU] NVAPI SDK not present at build time; using installed driver profile");
}
#endif
