#pragma once
#include <onnxruntime_cxx_api.h>
#include <dml_provider_factory.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <array>
#include <stdexcept>
#include <cstring>

namespace yolos {
// Exact-size BGR crops only. The upload and the detector run in order on
// the same DML queue. A synchronous CPU output completes both before reuse.
class DmlPackedInput {
    template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    const OrtDmlApi* api_ = nullptr;
    Ptr<ID3D12CommandQueue> queue_;
    Ptr<ID3D12Resource> upload_, input_;
    Ptr<ID3D12RootSignature> signature_;
    Ptr<ID3D12PipelineState> pipeline_;
    Ptr<ID3D12CommandAllocator> allocator_;
    Ptr<ID3D12GraphicsCommandList> commands_;
    Ptr<ID3D12Fence> fence_;
    void* allocation_ = nullptr;
    Ort::Value tensor_{nullptr};
    unsigned char* mapped_ = nullptr;
    size_t rowBytes_ = 0;
    int height_ = 0;
    bool pending_ = false;

    static void check(HRESULT result) {
        if (FAILED(result)) throw std::runtime_error("D3D12 input initialization failed");
    }
    static Ptr<ID3D12Resource> buffer(ID3D12Device* device, size_t bytes, bool upload) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_DEFAULT;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = bytes;
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (!upload) desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        Ptr<ID3D12Resource> out;
        check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            upload ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            nullptr, IID_PPV_ARGS(&out)));
        return out;
    }
    static constexpr char shader[] = R"(
        ByteAddressBuffer image : register(t0);
        RWStructuredBuffer<float4> rgb : register(u0);
        cbuffer Size : register(b0) { uint plane; };
        [numthreads(256,1,1)]
        void normalize(uint i : SV_DispatchThreadID) {
            uint3 p = image.Load3(i*12);
            uint4 b = uint4(p.x,p.x>>24,p.y>>16,p.z>>8);
            uint4 g = uint4(p.x>>8,p.y,p.y>>24,p.z>>16);
            uint4 r = uint4(p.x>>16,p.y>>8,p.z,p.z>>24);
            float scale = asfloat(0x3b808081);
            rgb[i] = float4(r & 255u)*scale;
            rgb[i+plane] = float4(g & 255u)*scale;
            rgb[i+plane*2] = float4(b & 255u)*scale;
        }
    )";
public:
    DmlPackedInput() = default;
    DmlPackedInput(const DmlPackedInput&) = delete;
    DmlPackedInput& operator=(const DmlPackedInput&) = delete;
    ~DmlPackedInput() {
        // A failed Run may have returned before consuming the dispatched work.
        if (pending_ && SUCCEEDED(queue_->Signal(fence_.Get(),1)))
            fence_->SetEventOnCompletion(1,nullptr);
        tensor_ = Ort::Value{nullptr};
        if (allocation_) Ort::GetApi().ReleaseStatus(api_->FreeGPUAllocation(allocation_));
        if (mapped_) upload_->Unmap(0,nullptr);
    }
    void initialize(Ort::SessionOptions& options, int size) {
        if (size < 320 || size > 640 || size % 32) throw std::runtime_error("Invalid DML crop size");
        const void* provider = nullptr;
        Ort::ThrowOnError(Ort::GetApi().GetExecutionProviderApi("DML",ORT_API_VERSION,&provider));
        api_ = static_cast<const OrtDmlApi*>(provider);
        if (!api_ || !api_->GetDMLCommandQueue) throw std::runtime_error("DML queue unavailable");
        // GetDMLCommandQueue returns the provider factory's borrowed pointer.
        ID3D12CommandQueue* borrowed = nullptr;
        Ort::ThrowOnError(api_->GetDMLCommandQueue(options, &borrowed));
        queue_ = borrowed;
        if (!queue_) throw std::runtime_error("Missing DML command queue");
        Ptr<ID3D12Device> device;
        check(queue_->GetDevice(IID_PPV_ARGS(&device)));
        // Resolve optional Windows shader tools only when DirectML is active.
        static const auto compiler = LoadLibraryExW(L"d3dcompiler_47.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        const auto d3d = GetModuleHandleW(L"d3d12.dll");
        if (!compiler || !d3d) throw std::runtime_error("No shader compiler");
        const auto compile = reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(compiler,"D3DCompile"));
        const auto serialize = reinterpret_cast<decltype(&D3D12SerializeRootSignature)>(
            GetProcAddress(d3d,"D3D12SerializeRootSignature"));
        if (!compile || !serialize) throw std::runtime_error("Missing D3D entry points");
        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[2].Constants.Num32BitValues = 1;
        D3D12_ROOT_SIGNATURE_DESC desc{3,params};
        Ptr<ID3DBlob> signature, code;
        check(serialize(&desc,D3D_ROOT_SIGNATURE_VERSION_1,&signature,nullptr));
        check(device->CreateRootSignature(0,signature->GetBufferPointer(),signature->GetBufferSize(),
            IID_PPV_ARGS(&signature_)));
        check(compile(shader,sizeof(shader)-1,nullptr,nullptr,nullptr,"normalize","cs_5_0",
            D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&code,nullptr));
        D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
        pipeline.pRootSignature = signature_.Get();
        pipeline.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        check(device->CreateComputePipelineState(&pipeline,IID_PPV_ARGS(&pipeline_)));
        rowBytes_ = size_t(size)*3;
        height_ = size;
        const auto bytes = rowBytes_*height_;
        upload_ = buffer(device.Get(),bytes,true);
        input_ = buffer(device.Get(),bytes*sizeof(float),false);
        D3D12_RANGE none{};
        check(upload_->Map(0,&none,reinterpret_cast<void**>(&mapped_)));
        const auto type = queue_->GetDesc().Type;
        check(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence_)));
        check(device->CreateCommandAllocator(type,IID_PPV_ARGS(&allocator_)));
        check(device->CreateCommandList(0,type,allocator_.Get(),pipeline_.Get(),IID_PPV_ARGS(&commands_)));
        commands_->SetComputeRootSignature(signature_.Get());
        commands_->SetComputeRootShaderResourceView(0,upload_->GetGPUVirtualAddress());
        commands_->SetComputeRootUnorderedAccessView(1,input_->GetGPUVirtualAddress());
        commands_->SetComputeRoot32BitConstant(2,size*size/4,0);
        commands_->Dispatch(size*size/1024,1,1);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barrier.UAV.pResource = input_.Get();
        commands_->ResourceBarrier(1,&barrier);
        check(commands_->Close());
        Ort::ThrowOnError(api_->CreateGPUAllocationFromD3DResource(input_.Get(),&allocation_));
        const std::array<int64_t,4> shape{1,3,size,size};
        Ort::MemoryInfo memory("DML",OrtDeviceAllocator,0,OrtMemTypeDefault);
        tensor_ = Ort::Value::CreateTensor(memory, allocation_, bytes*sizeof(float),
            shape.data(), shape.size(), ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT);
    }
    Ort::Value& prepare(const unsigned char* pixels, size_t stride) {
        if (pending_) throw std::runtime_error("Unfinished DML input");
        if (stride == rowBytes_) std::memcpy(mapped_,pixels,rowBytes_*height_);
        else for (int i = 0; i < height_; ++i) std::memcpy(mapped_+rowBytes_*i,pixels+stride*i,rowBytes_);
        ID3D12CommandList* cmd = commands_.Get();
        pending_ = true;
        queue_->ExecuteCommandLists(1,&cmd);
        return tensor_;
    }
    void completed() { pending_ = false; }
};
}
