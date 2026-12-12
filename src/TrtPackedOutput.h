#pragma once
#include "TrtRuntime.h"
#include <cuda.h>
#include <bit>
#include <cstdint>
#include <cstring>
#include <immintrin.h>
#include <stdexcept>

namespace trt {
// Keep one bit per source anchor and write only its winning record if
// accepted. The CPU walks the masks in order, including ties, before NMS.
// Stream completion makes all mapped writes visible to the owning thread.
class PackedOutput {
    struct alignas(16) Record {
        uint16_t x,y,w,h;
        float score;
        uint32_t label;
    };
    static_assert(sizeof(Record) == 16);
    CUmodule module_ = nullptr;
    CUfunction kernel_ = nullptr;
    decltype(&cuModuleUnload) unload_ = nullptr;
    decltype(&cuLaunchKernel) launch_ = nullptr;
    void* host_ = nullptr;
    void* mapped_ = nullptr;
    unsigned count_ = 0, classes_ = 0, words_ = 0;
    // One thread per candidate. The threshold is read from mapped memory
    // on every replay, so sliders and adaptive models need no graph rebuild.
    static constexpr char ptx[] = R"ptx(
.version 7.0
.target sm_75
.address_size 64
.visible .entry selectBoxes(.param .u64 src, .param .u64 dst, .param .u32 n, .param .u32 classes) {
    .reg .pred valid, higher, more, keep, first, finite;
    .reg .b32 i, total, block, tid, width, k, nc, label, bits, lane, word, xy, wh, e;
    .reg .b64 base, out, step, pos, offset, row;
    .reg .b16 half, x, y, w, h;
    .reg .f32 best, s, threshold;
    ld.param.u64 base, [src];
    ld.param.u64 out, [dst];
    ld.param.u32 total, [n];
    ld.param.u32 nc, [classes];
    mov.u32 block, %ctaid.x;
    mov.u32 width, %ntid.x;
    mov.u32 tid, %tid.x;
    mad.lo.u32 i, block, width, tid;
    setp.lt.u32 valid, i, total;
    mul.wide.u32 step, total, 2;
    mul.wide.u32 offset, i, 2;
    add.u64 pos, base, offset;
    shl.b64 row, step, 2;
    add.u64 row, pos, row;
    mov.u32 label, 0;
    mov.u32 k, 1;
    ld.global.f32 threshold, [out];
    mov.b16 half, 0;
    @valid ld.global.b16 half, [row];
    cvt.f32.f16 best, half;
    setp.ge.u32 more, k, nc;
    @more bra DONE;
LOOP:
    add.u64 row, row, step;
    @valid ld.global.b16 half, [row];
    cvt.f32.f16 s, half;
    setp.gt.f32 higher, s, best;
    @higher mov.f32 best, s;
    @higher mov.u32 label, k;
    add.u32 k, k, 1;
    setp.lt.u32 more, k, nc;
    @more bra LOOP;
DONE:
    and.b32 e, best, 0x7f800000;
    setp.ne.u32 finite, e, 0x7f800000;
    setp.gt.and.f32 keep, best, threshold, valid;
    and.pred keep, keep, finite;
    vote.sync.ballot.b32 bits, keep, 0xffffffff;
    mov.u32 lane, %laneid;
    setp.eq.and.u32 first, lane, 0, valid;
    shr.u32 word, i, 5;
    mul.wide.u32 offset, word, 4;
    add.u64 row, out, offset;
    @first st.global.u32 [row+64], bits;
    @!keep ret;
    ld.global.b16 x, [pos];
    add.u64 pos, pos, step;
    ld.global.b16 y, [pos];
    add.u64 pos, pos, step;
    ld.global.b16 w, [pos];
    add.u64 pos, pos, step;
    ld.global.b16 h, [pos];
    mov.b32 xy, {x,y};
    mov.b32 wh, {w,h};
    add.u32 word, total, 127;
    shr.u32 word, word, 7;
    add.u32 i, i, word;
    mul.wide.u32 offset, i, 16;
    add.u64 row, out, offset;
    st.global.v4.b32 [row+64], {xy,wh,best,label};
    ret;
}
)ptx";
public:
    PackedOutput() = default;
    PackedOutput(const PackedOutput&) = delete;
    PackedOutput& operator=(const PackedOutput&) = delete;
    ~PackedOutput() { reset(); }
    void reset() {
        if (host_) library().cudaFreeHost(host_);
        if (module_) unload_(module_);
        host_ = mapped_ = nullptr;
        module_ = nullptr;
        kernel_ = nullptr;
    }
    bool available() const { return mapped_ != nullptr; }
    void initialize(int candidates, int classes) {
        if (candidates < 1024 || candidates > 65536 || classes < 1 || classes > 128) return;
        const auto driver = GetModuleHandleW(L"nvcuda.dll");
        if (!driver) return;
        const auto load = reinterpret_cast<decltype(&cuModuleLoadData)>(GetProcAddress(driver,"cuModuleLoadData"));
        const auto find = reinterpret_cast<decltype(&cuModuleGetFunction)>(GetProcAddress(driver,"cuModuleGetFunction"));
        const auto map = reinterpret_cast<decltype(&cuMemHostGetDevicePointer)>(GetProcAddress(driver,"cuMemHostGetDevicePointer_v2"));
        unload_ = reinterpret_cast<decltype(unload_)>(GetProcAddress(driver,"cuModuleUnload"));
        launch_ = reinterpret_cast<decltype(launch_)>(GetProcAddress(driver,"cuLaunchKernel"));
        if (!load || !find || !map || !unload_ || !launch_) return;
        count_ = candidates;
        classes_ = classes;
        words_ = (count_+31)/32;
        CUdeviceptr ptr = 0;
        if (load(&module_,ptx) != CUDA_SUCCESS || find(&kernel_,module_,"selectBoxes") != CUDA_SUCCESS ||
            library().cudaHostAlloc(&host_,64 + ((count_+127)/128 + count_)*sizeof(Record),cudaHostAllocMapped) != cudaSuccess ||
            map(&ptr,host_,0) != CUDA_SUCCESS) {
            reset();
            return;
        }
        mapped_ = reinterpret_cast<void*>(ptr);
    }
    void threshold(float value) { std::memcpy(host_,&value,sizeof(value)); }
    bool enqueue(void* output, cudaStream_t stream) {
        void* args[] = {&output,&mapped_,&count_,&classes_};
#ifdef SAGA_TRT_TEST
        if (failLaunch) return false;
#endif
        return launch_(kernel_,(count_+255)/256,1,1,256,1,1,0,stream,args,nullptr) == CUDA_SUCCESS;
    }
#ifdef SAGA_TRT_TEST
    bool failLaunch = false;
#endif
    template<class Append> void visit(Append&& append) const {
        const auto* masks = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(host_)+64);
        const auto* records = reinterpret_cast<const Record*>(masks) + (count_+127)/128;
        for (unsigned w = 0; w < words_; ++w) {
            for (unsigned bits = masks[w]; bits; bits &= bits-1) {
                const unsigned i = w*32 + std::countr_zero(bits);
                const auto& box = records[i];
                const auto v = _mm_cvtph_ps(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(&box)));
                alignas(16) float coords[4];
                _mm_store_ps(coords,v);
                append(i,box.score,int(box.label),coords[0],coords[1],coords[2],coords[3]);
            }
        }
    }
};
}
