#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "GpuPerformance.h"
#include <winternl.h>
#include <d3dkmthk.h>

namespace gpu_performance {
int prioritizeProcess() noexcept {
    if (!enabled()) return -1;
    static const auto gdi = LoadLibraryExW(L"gdi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!gdi) return -1;
    auto setClass = reinterpret_cast<decltype(&D3DKMTSetProcessSchedulingPriorityClass)>(
        GetProcAddress(gdi, "D3DKMTSetProcessSchedulingPriorityClass"));
    auto getClass = reinterpret_cast<decltype(&D3DKMTGetProcessSchedulingPriorityClass)>(
        GetProcAddress(gdi, "D3DKMTGetProcessSchedulingPriorityClass"));
    if (!setClass || !getClass) return -1;
    const HANDLE self = GetCurrentProcess();
    D3DKMT_SCHEDULINGPRIORITYCLASS current{};
    if (getClass(self, &current) >= 0 && current >= D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH) return current;
    if (setClass(self, D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH) < 0 && current < D3DKMT_SCHEDULINGPRIORITYCLASS_ABOVE_NORMAL)
        (void)setClass(self, D3DKMT_SCHEDULINGPRIORITYCLASS_ABOVE_NORMAL);
    return getClass(self, &current) >= 0 ? static_cast<int>(current) : -1;
}
}
