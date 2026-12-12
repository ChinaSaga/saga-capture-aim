#pragma once
#include "TrtRuntime.h"
#include <cuda.h>
#include <stdexcept>

namespace trt {
// Driver JIT keeps this optional kernel independent of the installed GPU
// architecture. The BGR crop is tight in staging even when the source is an ROI.
class PackedInput {
    CUmodule module_ = nullptr;
    CUfunction kernel_ = nullptr;
    void* device_ = nullptr;
    decltype(&cuModuleUnload) unload_ = nullptr;
    decltype(&cuLaunchKernel) launch_ = nullptr;

    static constexpr char ptx_[] = R"ptx(
.version 7.0
.target sm_75
.address_size 64
.visible .entry normalize(.param .u64 bgr, .param .u64 chw, .param .u32 pixels) {
    .reg .pred done;
    .reg .b16 h;
    .reg .b32 i, n, block, tid, width, channel;
    .reg .b64 src, dst, offset, plane;
    .reg .f32 f;
    ld.param.u32 n, [pixels];
    mov.u32 block, %ctaid.x;
    mov.u32 width, %ntid.x;
    mov.u32 tid, %tid.x;
    mad.lo.u32 i, block, width, tid;
    setp.ge.u32 done, i, n;
    @done ret;
    ld.param.u64 src, [bgr];
    ld.param.u64 dst, [chw];
    mul.wide.u32 offset, i, 3;
    add.u64 src, src, offset;
    mul.wide.u32 offset, i, 2;
    add.u64 dst, dst, offset;
    mul.wide.u32 plane, n, 2;
    ld.global.u8 channel, [src+2];
    cvt.rn.f32.u32 f, channel;
    mul.rn.f32 f, f, 0f3B808081;
    cvt.rn.f16.f32 h, f;
    st.global.b16 [dst], h;
    add.u64 dst, dst, plane;
    ld.global.u8 channel, [src+1];
    cvt.rn.f32.u32 f, channel;
    mul.rn.f32 f, f, 0f3B808081;
    cvt.rn.f16.f32 h, f;
    st.global.b16 [dst], h;
    add.u64 dst, dst, plane;
    ld.global.u8 channel, [src];
    cvt.rn.f32.u32 f, channel;
    mul.rn.f32 f, f, 0f3B808081;
    cvt.rn.f16.f32 h, f;
    st.global.b16 [dst], h;
    ret;
}
)ptx";
public:
    PackedInput() = default;
    PackedInput(const PackedInput&) = delete;
    PackedInput& operator=(const PackedInput&) = delete;
    ~PackedInput() { reset(); }
    void reset() {
        if (device_) library().cudaFree(device_);
        if (module_) unload_(module_);
        device_ = nullptr;
        module_ = nullptr;
        kernel_ = nullptr;
    }
    void initialize(size_t bytes) {
        // CUDA runtime initialization has already established the primary context.
        const auto driver = GetModuleHandleW(L"nvcuda.dll");
        if (!driver) return;
        const auto load = reinterpret_cast<decltype(&cuModuleLoadData)>(GetProcAddress(driver, "cuModuleLoadData"));
        const auto find = reinterpret_cast<decltype(&cuModuleGetFunction)>(GetProcAddress(driver, "cuModuleGetFunction"));
        unload_ = reinterpret_cast<decltype(unload_)>(GetProcAddress(driver, "cuModuleUnload"));
        launch_ = reinterpret_cast<decltype(launch_)>(GetProcAddress(driver, "cuLaunchKernel"));
        if (!load || !find || !unload_ || !launch_) return;
        if (load(&module_, ptx_) != CUDA_SUCCESS || find(&kernel_, module_, "normalize") != CUDA_SUCCESS ||
            library().cudaMalloc(&device_, bytes) != cudaSuccess) reset();
    }
    bool available() const { return device_ != nullptr; }
    bool enqueue(void* host, void* input, size_t bytes, cudaStream_t stream) {
        checkCuda(library().cudaMemcpyAsync(device_, host, bytes, cudaMemcpyHostToDevice, stream), "Upload packed BGR input");
        unsigned pixels = static_cast<unsigned>(bytes / 3);
        void* args[] = { &device_, &input, &pixels };
#ifdef SAGA_TRT_TEST
        if (failLaunch) return false;
#endif
        return launch_(kernel_, (pixels + 255) / 256, 1, 1, 256, 1, 1, 0, stream, args, nullptr) == CUDA_SUCCESS;
    }
#ifdef SAGA_TRT_TEST
    bool failLaunch = false;
#endif
};
}
