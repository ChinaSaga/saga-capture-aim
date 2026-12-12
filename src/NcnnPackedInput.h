#pragma once
#include <net.h>
#include <command.h>
#include <pipeline.h>
#include <cstring>

// Vulkan path for unscaled, unpadded 3-channel FP16 models. Each invocation
// unpacks four BGR pixels and writes two half pairs per RGB plane.
class NcnnPackedInput {
    static constexpr const char* shader = R"(#version 450
layout(binding = 0) readonly buffer Source { uint bgr[]; };
layout(binding = 1) writeonly buffer Target { uint rgb[]; };
layout(push_constant) uniform parameter { uint plane; } p;
void store4(uint pos, uvec4 bytes) {
    vec4 values = vec4(bytes & 255u) * uintBitsToFloat(0x3b808081u);
    rgb[pos] = packHalf2x16(values.xy);
    rgb[pos+1] = packHalf2x16(values.zw);
}
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i*2 >= p.plane) return;
    uint a = bgr[i*3], b = bgr[i*3+1], c = bgr[i*3+2];
    store4(i*2, uvec4(a>>16,b>>8,c,c>>24));
    store4(i*2+p.plane, uvec4(a>>8,b,b>>24,c>>16));
    store4(i*2+p.plane*2, uvec4(a,a>>24,b>>16,c>>8));
}
)";
    const ncnn::VulkanDevice* device_;
    ncnn::Pipeline pipeline_;
    ncnn::VkStagingAllocator staging_;
    ncnn::VkMat upload_;
    std::vector<ncnn::vk_constant_type> constants_{1};
    ncnn::Mat dispatch_;
    int size_ = 0;
public:
    explicit NcnnPackedInput(const ncnn::VulkanDevice* device)
        : device_(device), pipeline_(device), staging_(device) {}
    bool init(int size, const ncnn::Option& opt) {
        size_ = size;
        std::vector<uint32_t> spirv;
        if (ncnn::compile_spirv_module(shader, opt, spirv)) return false;
        pipeline_.set_local_size_xyz(128,1,1);
        if (pipeline_.create(spirv.data(),spirv.size()*sizeof(uint32_t),{})) return false;
        upload_.create(size*size*3/4, size_t(4), &staging_);
        constants_[0].i = size*size/2;
        dispatch_.dims = 1;
        dispatch_.w = size*size/4;
        dispatch_.h = dispatch_.d = dispatch_.c = 1;
        return !upload_.empty() && upload_.mapped_ptr();
    }
    bool run(const unsigned char* data, size_t stride, const ncnn::Net& net,
             int inputIndex, int outputIndex, ncnn::Mat& out) {
        auto* mapped = static_cast<unsigned char*>(upload_.mapped_ptr());
        const size_t row = size_t(size_)*3;
        if (stride == row) std::memcpy(mapped, data, row*size_);
        else for (int y = 0; y < size_; ++y) std::memcpy(mapped+y*row,data+y*stride,row);
        if (staging_.flush(upload_.data)) return false;
        upload_.data->access_flags = VK_ACCESS_HOST_WRITE_BIT;
        upload_.data->stage_flags = VK_PIPELINE_STAGE_HOST_BIT;
        struct Lease {
            const ncnn::VulkanDevice* device;
            ncnn::VkAllocator* allocator;
            ~Lease() { if (allocator) device->reclaim_blob_allocator(allocator); }
        } lease{device_,device_->acquire_blob_allocator()};
        if (!lease.allocator) return false;
        auto opt = net.opt;
        opt.blob_vkallocator = opt.workspace_vkallocator = lease.allocator;
        opt.staging_vkallocator = &staging_;
        ncnn::VkMat input(size_,size_,3,size_t(2),1,lease.allocator), output;
        if (input.empty() || input.cstep != size_t(size_)*size_) return false;
        auto ex = net.create_extractor();
        ex.set_blob_vkallocator(lease.allocator);
        ex.set_workspace_vkallocator(lease.allocator);
        ex.set_staging_vkallocator(&staging_);
        ncnn::VkCompute cmd(device_);
        cmd.record_pipeline(&pipeline_, {upload_,input}, {}, constants_, dispatch_);
        if (ex.input(inputIndex,input) || ex.extract(outputIndex,output,cmd) || output.empty()) return false;
        opt.use_packing_layout = false;
        const bool half = output.dims == 2 && output.elempack == 1 && output.elemsize == sizeof(uint16_t);
        if (half) cmd.record_clone(output,out,opt);
        else cmd.record_download(output,out,opt);
        return cmd.submit_and_wait() == 0 && !out.empty() &&
            out.elemsize == (half ? sizeof(uint16_t) : sizeof(float)) && out.elempack == 1 && out.w > 0 && out.h > 4 &&
            (out.dims == 2 || (out.dims == 3 && out.c == 1));
    }
};
