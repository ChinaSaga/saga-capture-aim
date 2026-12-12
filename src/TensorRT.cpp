#include "EncodedImage.h"
#include "FilePaths.h"
#include "Inference.h"
#include "TrtRuntime.h"
#include "TrtPackedInput.h"
#include "TrtPackedOutput.h"
#include "GpuPerformance.h"
#include "preprocessing.hpp"
#include "nms.hpp"
#include "YoloScores.h"
#include <filesystem>
#include <fstream>
#include <memory>
#include <map>
#include <stdexcept>
#include <cstring>
#include <immintrin.h>
#include <chrono>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

namespace {
class TrtLogger : public nvinfer1::ILogger {
public:
    std::string error() { std::lock_guard<std::mutex> guard(lock_); return error_; }
    void log(Severity severity, const char* message) noexcept override {
        if (severity <= Severity::kERROR && message) try { std::lock_guard<std::mutex> guard(lock_); error_ = message; } catch (...) {}
    }
private:
    std::mutex lock_;
    std::string error_;
};
static size_t elements(const nvinfer1::Dims& dims) {
    if (dims.nbDims < 1 || dims.nbDims > 8) throw std::runtime_error("Invalid TensorRT tensor dimensions");
    size_t count = 1;
    for (int i = 0; i < dims.nbDims; ++i) {
        if (dims.d[i] <= 0 || size_t(dims.d[i]) > 536870912 / count) throw std::runtime_error("Unresolved or oversized TensorRT tensor. Reconvert with a fixed input size.");
        count *= size_t(dims.d[i]);
    }
    return count;
}
static size_t bytesPer(nvinfer1::DataType type) {
    if (type == nvinfer1::DataType::kFLOAT) return 4;
    if (type == nvinfer1::DataType::kHALF) return 2;
    throw std::runtime_error("TensorRT engine I/O must be FP32 or FP16. Reconvert the original detection ONNX model.");
}
class Detector {
public:
    TrtLogger logger;
    std::unique_ptr<nvinfer1::IRuntime> runtime;
    std::unique_ptr<nvinfer1::ICudaEngine> engine;
    std::unique_ptr<nvinfer1::IExecutionContext> context;
    void* gpuInput = nullptr; void* gpuOutput = nullptr;
    void* cpuInput = nullptr; void* cpuOutput = nullptr;
    cudaStream_t stream = nullptr;
    struct Graph {
        cudaGraph_t captured = nullptr;
        cudaGraphExec_t executable = nullptr;
        bool attempted = false;
        void destroy(trt::RuntimeLibrary& api) {
            if (executable) api.cudaGraphExecDestroy(executable);
            if (captured) api.cudaGraphDestroy(captured);
            executable = nullptr; captured = nullptr;
        }
    } hostGraph, packedGraph;
    trt::PackedInput packedInput;
    trt::PackedOutput packedOutput;
    bool usePacked = false;
    // Active graph is exposed by the existing diagnostic benchmarks.
    cudaGraphExec_t graphExec = nullptr;
    cudaEvent_t completion = nullptr;
    cudaEvent_t profileStart = nullptr, profileEnd = nullptr;
    TrtTiming timing;
    bool blockingSync = false;
    Microsoft::WRL::ComPtr<ID3D11Device> powerDevice;

    void attachPowerProfile(int device) noexcept {
        // On this WDDM laptop the driver's per-application power policy is
        // ignored by a pure CUDA process. A D3D device on the SAME adapter lets
        // the driver recognize its graphics application profile. It submits no
        // draws, owns no swap chain and never changes global clocks/settings.
        // A profile must be configured separately; this does not force P0 on
        // other users' machines. Failure must not disable TensorRT inference.
        try {
            char disabled[16]{};
            if (GetEnvironmentVariableA("SAGA_TRT_POWER_PROFILE", disabled, sizeof(disabled)) && !strcmp(disabled,"0")) return;
            // Public CUDA driver API: CUdevice/CUresult are integers. CUDA has
            // already loaded nvcuda.dll through cudaSetDevice; do not load an
            // extra driver module or require a CUDA Toolkit driver import lib.
            const auto driver = GetModuleHandleW(L"nvcuda.dll");
            if (!driver) return;
            using GetDevice = int (WINAPI*)(int*, int);
            using GetLuid = int (WINAPI*)(char*, unsigned*, int);
            const auto getDevice = reinterpret_cast<GetDevice>(GetProcAddress(driver, "cuDeviceGet"));
            const auto getLuid = reinterpret_cast<GetLuid>(GetProcAddress(driver, "cuDeviceGetLuid"));
            if (!getDevice || !getLuid) return;
            char luid[8]{}; unsigned nodeMask = 0;
            int cudaDevice = 0;
            if (getDevice(&cudaDevice, device) != 0 || getLuid(luid, &nodeMask, cudaDevice) != 0) return;
            Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
            if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return;
            for (UINT i = 0;; ++i) {
                Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
                if (FAILED(factory->EnumAdapters1(i, &adapter))) break;
                DXGI_ADAPTER_DESC1 desc{};
                if (FAILED(adapter->GetDesc1(&desc)) || memcmp(&desc.AdapterLuid, luid, sizeof(luid))) continue;
                D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                    nullptr, 0, D3D11_SDK_VERSION, &powerDevice, nullptr, nullptr);
                break;
            }
        } catch (...) {}
    }
    nvinfer1::DataType inputType{}, outputType{};
    size_t inputCount = 0, outputCount = 0, inputBytes = 0, outputBytes = 0;
    cv::Size shape;
    int features = 0, candidates = 0;
    yolos::preprocessing::InferenceBuffer preprocessing;
    std::vector<yolos::BoundingBox> boxes;
    std::vector<float> scores;
    std::vector<int> labels, indices;
    yolos::nms::NMSWorkspace nms;

    ~Detector() {
        auto& api = trt::library();
        if (stream) api.cudaStreamSynchronize(stream);
        hostGraph.destroy(api);
        packedGraph.destroy(api);
        packedInput.reset();
        packedOutput.reset();
        if (completion) api.cudaEventDestroy(completion);
        if (profileStart) api.cudaEventDestroy(profileStart);
        if (profileEnd) api.cudaEventDestroy(profileEnd);
        context.reset(); engine.reset(); runtime.reset();
        if (gpuInput) api.cudaFree(gpuInput);
        if (gpuOutput) api.cudaFree(gpuOutput);
        if (cpuInput) api.cudaFreeHost(cpuInput);
        if (cpuOutput) api.cudaFreeHost(cpuOutput);
        if (stream) api.cudaStreamDestroy(stream);
    }
    void load(const std::filesystem::path& path) {
        std::ifstream input(path, std::ios::binary | std::ios::ate);
        if (!input) throw std::runtime_error("Cannot open TensorRT engine file");
        const auto length = input.tellg();
        if (length < 1 || length > std::streamoff(2ull * 1024 * 1024 * 1024)) throw std::runtime_error("Invalid TensorRT engine file size");
        std::vector<char> data(static_cast<size_t>(length)); input.seekg(0);
        if (!input.read(data.data(), data.size())) throw std::runtime_error("Cannot read TensorRT engine file");
        auto& api = trt::library(); api.ensure();
        int devices = 0; trt::checkCuda(api.cudaGetDeviceCount(&devices), "CUDA device discovery");
        if (!devices) throw std::runtime_error("TensorRT requires a supported NVIDIA GPU");
        trt::checkCuda(api.cudaSetDevice(0), "Select NVIDIA GPU");
        attachPowerProfile(0);
        runtime.reset(api.createRuntime(logger));
        if (!runtime) throw std::runtime_error("Cannot create TensorRT runtime: " + logger.error());
        engine.reset(runtime->deserializeCudaEngine(data.data(), data.size()));
        if (!engine) throw std::runtime_error("Engine load failed. Reconvert ONNX on this GPU with TensorRT 11.3: " + logger.error());
        if (engine->getNbIOTensors() != 2) throw std::runtime_error("Only one-input, one-output raw YOLO detection engines are supported; export without embedded NMS, segmentation or pose outputs.");
        std::string inName, outName;
        for (int i = 0; i < 2; ++i) {
            const char* name = engine->getIOTensorName(i);
            if (engine->getTensorIOMode(name) == nvinfer1::TensorIOMode::kINPUT) { if (!inName.empty()) throw std::runtime_error("Engine has multiple inputs"); inName = name; }
            else { if (!outName.empty()) throw std::runtime_error("Engine has multiple outputs"); outName = name; }
            if (engine->getTensorFormat(name) != nvinfer1::TensorFormat::kLINEAR || engine->getTensorLocation(name) != nvinfer1::TensorLocation::kDEVICE) throw std::runtime_error("TensorRT I/O must use linear device tensors");
        }
        if (inName.empty() || outName.empty()) throw std::runtime_error("Missing YOLO input/output");
        context.reset(engine->createExecutionContext());
        if (!context) throw std::runtime_error("Cannot create TensorRT execution context: " + logger.error());
        auto inputShape = engine->getTensorShape(inName.c_str());
        bool dynamic = false; for (int i = 0; i < inputShape.nbDims; ++i) dynamic |= inputShape.d[i] < 0;
        if (dynamic) inputShape = engine->getProfileShape(inName.c_str(), 0, nvinfer1::OptProfileSelector::kOPT);
        if (inputShape.nbDims != 4 || inputShape.d[0] != 1 || inputShape.d[1] != 3 || inputShape.d[2] < 1 || inputShape.d[3] < 1 || inputShape.d[2] > 4096 || inputShape.d[3] > 4096) throw std::runtime_error("Input must be NCHW [1,3,H,W], H/W <=4096. Reconvert with a fixed size.");
        if (dynamic && !context->setInputShape(inName.c_str(), inputShape)) throw std::runtime_error("Cannot set the engine optimization-profile input size");
        const auto outputShape = context->getTensorShape(outName.c_str());
        if (outputShape.nbDims != 3 || outputShape.d[0] != 1 || outputShape.d[1] < 5 || outputShape.d[1] > 4100 || outputShape.d[2] <= outputShape.d[1]) throw std::runtime_error("Output must be raw YOLOv8/v11 channels-first [1,4+classes,boxes]. Legacy objectness, row-major, embedded NMS, pose and segmentation outputs require a different export.");
        inputType = engine->getTensorDataType(inName.c_str()); outputType = engine->getTensorDataType(outName.c_str());
        inputCount = elements(inputShape); outputCount = elements(outputShape);
        inputBytes = inputCount * bytesPer(inputType); outputBytes = outputCount * bytesPer(outputType);
        shape = cv::Size(int(inputShape.d[3]), int(inputShape.d[2])); features = int(outputShape.d[1]); candidates = int(outputShape.d[2]);
        trt::checkCuda(api.cudaMalloc(&gpuInput, inputBytes), "Allocate input GPU buffer");
        trt::checkCuda(api.cudaMalloc(&gpuOutput, outputBytes), "Allocate output GPU buffer");
        trt::checkCuda(api.cudaHostAlloc(&cpuInput, inputBytes, cudaHostAllocDefault), "Allocate pinned input buffer");
        int lowest = 0, highest = 0;
        const bool priorityStream = gpu_performance::enabled() && api.cudaDeviceGetStreamPriorityRange &&
            api.cudaStreamCreateWithPriority &&
            api.cudaDeviceGetStreamPriorityRange(&lowest, &highest) == cudaSuccess &&
            api.cudaStreamCreateWithPriority(&stream, cudaStreamNonBlocking, highest) == cudaSuccess;
        if (!priorityStream)
            trt::checkCuda(api.cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking), "Create inference stream");
#ifdef SAGA_BENCH_CAPTURE
        std::printf("CUDA stream priority=%d range=[%d,%d]\n",priorityStream ? highest : 0,highest,lowest);
#endif
        if (!context->setTensorAddress(inName.c_str(), gpuInput) || !context->setTensorAddress(outName.c_str(), gpuOutput)) throw std::runtime_error("Cannot bind persistent TensorRT buffers");
        boxes.reserve(256); scores.reserve(256); labels.reserve(256); indices.reserve(99);
        char graphSetting[16]{};
        hostGraph.attempted = packedGraph.attempted =
            GetEnvironmentVariableA("SAGA_TRT_CUDA_GRAPH", graphSetting, sizeof(graphSetting)) && !strcmp(graphSetting, "0");
        char packedSetting[16]{};
        const bool packedDisabled = GetEnvironmentVariableA("SAGA_TRT_PACKED_INPUT", packedSetting, sizeof(packedSetting)) && !strcmp(packedSetting, "0");
        if (!packedDisabled && inputType == nvinfer1::DataType::kHALF && shape.width == shape.height &&
            shape.width >= 320 && shape.width <= 640 && shape.width % 32 == 0)
            packedInput.initialize(inputCount);
        char outputSetting[16]{};
        if (outputType == nvinfer1::DataType::kHALF &&
            !(GetEnvironmentVariableA("SAGA_TRT_PACKED_OUTPUT", outputSetting, sizeof(outputSetting)) && !strcmp(outputSetting,"0")))
            packedOutput.initialize(candidates,features-4);
        if (!packedOutput.available())
            trt::checkCuda(api.cudaHostAlloc(&cpuOutput, outputBytes, cudaHostAllocDefault), "Allocate pinned output buffer");
#ifdef SAGA_BENCH_CAPTURE
        std::printf("TRT input=%zu output=%zu features=%d packed=%d sparse=%d\n",inputBytes,outputBytes,features,packedInput.available(),packedOutput.available());
#endif
        char blockingSetting[16]{};
        blockingSync = GetEnvironmentVariableA("SAGA_TRT_BLOCKING_SYNC", blockingSetting, sizeof(blockingSetting)) && !strcmp(blockingSetting, "1");
        // Default event synchronization spins for short, latency-sensitive
        // inference. Explicit =1 preserves the lower-CPU blocking option.
        const unsigned completionFlags = cudaEventDisableTiming | (blockingSync ? cudaEventBlockingSync : 0);
        trt::checkCuda(api.cudaEventCreateWithFlags(&completion, completionFlags), "Create inference completion event");
        char profileSetting[16]{};
        if (GetEnvironmentVariableA("SAGA_TRT_PROFILE", profileSetting, sizeof(profileSetting)) && !strcmp(profileSetting, "1")) {
            trt::checkCuda(api.cudaEventCreateWithFlags(&profileStart, cudaEventDefault), "Create profiling start event");
            trt::checkCuda(api.cudaEventCreateWithFlags(&profileEnd, cudaEventDefault), "Create profiling end event");
        }
    }
    void prepareHost(const cv::Mat& image) {
        cv::Size actual;
        if (inputType == nvinfer1::DataType::kFLOAT)
            yolos::preprocessing::letterBoxToBlob(image, preprocessing, 3, shape, actual, false,
                std::span<float>(static_cast<float*>(cpuInput), inputCount));
        else
            yolos::preprocessing::letterBoxToBlob(image, preprocessing, 3, shape, actual, false,
                std::span<uint16_t>(static_cast<uint16_t*>(cpuInput), inputCount));
    }
    void enqueueCopies(const cv::Mat* frame = nullptr) {
        auto& api = trt::library();
        // During capture only abandon the graph. Outside capture, a rejected
        // optional kernel can fall back after outstanding work has drained.
        if (usePacked && !packedInput.enqueue(cpuInput, gpuInput, inputCount, stream)) {
            if (!frame) throw std::runtime_error("Cannot capture packed input");
            trt::checkCuda(api.cudaStreamSynchronize(stream), "Drain packed input upload");
            packedGraph.destroy(api);
            packedInput.reset();
            usePacked = false;
            prepareHost(*frame);
        }
        if (!usePacked) trt::checkCuda(api.cudaMemcpyAsync(gpuInput, cpuInput, inputBytes, cudaMemcpyHostToDevice, stream), "Upload YOLO input");
        if (!context->enqueueV3(stream)) throw std::runtime_error("TensorRT inference failed: " + logger.error());
        if (packedOutput.available()) {
            if (packedOutput.enqueue(gpuOutput, stream)) return;
            if (!frame) throw std::runtime_error("Cannot capture packed output");
            trt::checkCuda(api.cudaStreamSynchronize(stream), "Drain inference before output fallback");
            trt::checkCuda(api.cudaHostAlloc(&cpuOutput, outputBytes, cudaHostAllocDefault), "Allocate fallback output");
            for (auto* graph : {&packedGraph, &hostGraph}) {
                if (graph->executable) graph->attempted = false;
                graph->destroy(api);
            }
            graphExec = nullptr;
            packedOutput.reset();
        }
        trt::checkCuda(api.cudaMemcpyAsync(cpuOutput, gpuOutput, outputBytes, cudaMemcpyDeviceToHost, stream), "Read YOLO output");
    }
    void captureGraph(Graph& state) {
        state.attempted = true;
        auto& api = trt::library();
        bool capturing = false;
        try {
            trt::checkCuda(api.cudaStreamBeginCapture(stream, cudaStreamCaptureModeThreadLocal), "Begin CUDA graph capture");
            capturing = true;
            enqueueCopies();
            const auto ended = api.cudaStreamEndCapture(stream, &state.captured); capturing = false;
            trt::checkCuda(ended, "End CUDA graph capture");
            trt::checkCuda(api.cudaGraphInstantiate(&state.executable, state.captured, 0), "Instantiate CUDA graph");
        } catch (const std::exception& e) {
            // The first ordinary inference already succeeded. Unsupported capture
            // falls back to ordinary enqueue; future inference errors still throw.
            if (capturing) { cudaGraph_t abandoned = nullptr; api.cudaStreamEndCapture(stream, &abandoned); if (abandoned) api.cudaGraphDestroy(abandoned); }
            state.destroy(api);
            const std::string warning = std::string("TensorRT CUDA graph unavailable; ordinary inference retained: ") + e.what() + "\n";
            OutputDebugStringA(warning.c_str());
        }
    }
    int detect(const cv::Mat& image, float conf, float iou, DetectObject* out) {
        using Clock = std::chrono::steady_clock;
        const bool profiling = profileStart != nullptr;
        const auto t0 = profiling ? Clock::now() : Clock::time_point{};
        // Normalize directly into pinned input. FP16 uses the same FP32
        // multiply then round-to-nearest conversion, without a full scratch tensor.
        usePacked = packedInput.available() && image.type() == CV_8UC3 && image.size() == shape;
        if (packedOutput.available()) packedOutput.threshold(conf);
        if (usePacked) {
            // Reuse pinned input storage. The next letterbox must refill padding
            // because these BGR bytes overwrite the host-side planar tensor.
            preprocessing.lastBlob = nullptr;
            if (image.isContinuous()) std::memcpy(cpuInput, image.data, inputCount);
            else {
                const size_t rowBytes = size_t(shape.width) * 3;
                for (int y = 0; y < shape.height; ++y)
                    std::memcpy(static_cast<unsigned char*>(cpuInput) + rowBytes * y, image.ptr(y), rowBytes);
            }
        } else prepareHost(image);
        auto& api = trt::library();
        const auto t1 = profiling ? Clock::now() : Clock::time_point{};
        if (profiling) trt::checkCuda(api.cudaEventRecord(profileStart, stream), "Record profiling start");
        const auto graph = usePacked ? packedGraph.executable : hostGraph.executable;
        if (graph) trt::checkCuda(api.cudaGraphLaunch(graph, stream), "Launch YOLO CUDA graph");
        else enqueueCopies(&image);
        if (profiling) trt::checkCuda(api.cudaEventRecord(profileEnd, stream), "Record profiling end");
        const auto t2 = profiling ? Clock::now() : Clock::time_point{};
        if (completion) {
            // Record outside capture, after all copies/kernels (or graph replay).
            // Event flags select spin or blocking without device-wide flags.
            trt::checkCuda(api.cudaEventRecord(completion, stream), "Record YOLO inference completion");
            trt::checkCuda(api.cudaEventSynchronize(completion), "Wait for YOLO completion");
        } else trt::checkCuda(api.cudaStreamSynchronize(stream), "Wait for YOLO inference");
        const auto t3 = profiling ? Clock::now() : Clock::time_point{};
        Graph& activeGraph = usePacked ? packedGraph : hostGraph;
        if (!activeGraph.attempted) captureGraph(activeGraph);
        graphExec = activeGraph.executable;
        float scale, padX, padY; yolos::preprocessing::getScalePad(image.size(), shape, scale, padX, padY); const float inv = 1.f / scale;
        boxes.clear(); scores.clear(); labels.clear();
        const auto append = [&](size_t, float score, int label, float cx, float cy, float w, float h) {
            if (!std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(w) || !std::isfinite(h) || w <= 0 || h <= 0) return;
            const float x = (cx - w * .5f - padX) * inv, y = (cy - h * .5f - padY) * inv;
            // Bounds before integer conversion avoid undefined conversion of
            // malformed engine output while preserving normal YOLO rounding.
            if (std::fabs(x) > 1e8f || std::fabs(y) > 1e8f || w * inv > 1e8f || h * inv > 1e8f) return;
            yolos::BoundingBox box;
            box.x = std::clamp(int(x), 0, image.cols - 1); box.y = std::clamp(int(y), 0, image.rows - 1);
            box.width = std::clamp(int(w * inv), 1, image.cols - box.x); box.height = std::clamp(int(h * inv), 1, image.rows - box.y);
            boxes.push_back(box); scores.push_back(score); labels.push_back(label);
        };
        if (packedOutput.available()) packedOutput.visit(append);
        else if (outputType == nvinfer1::DataType::kHALF)
            forEachYoloBox(static_cast<const uint16_t*>(cpuOutput), candidates, features - 4, conf, append);
        else
            forEachYoloBox(static_cast<const float*>(cpuOutput), candidates, features - 4, conf, append);
        yolos::nms::NMSBoxesBatched(boxes, scores, labels, conf, iou, indices, nms, 99);
        int count = 0; for (int i : indices) { if (count == 99) break; const auto& box = boxes[i]; out[count++] = {float(box.x), float(box.y), float(box.width), float(box.height), labels[i], scores[i]}; }
        if (profiling) {
            const auto t4 = Clock::now();
            auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b-a).count(); };
            timing.preprocessMs = ms(t0,t1); timing.submitMs = ms(t1,t2);
            timing.waitMs = ms(t2,t3); timing.postprocessMs = ms(t3,t4);
            timing.graphActive = graphExec != nullptr; timing.blockingSync = blockingSync;
            trt::checkCuda(api.cudaEventElapsedTime(&timing.gpuMs, profileStart, profileEnd), "Read GPU profiling time");
        }
        return count;
    }
};
Detector* detector = nullptr;
std::map<std::wstring, std::unique_ptr<Detector>> detectors;
std::string lastError;
}
TrtTiming trtLastTiming() { return detector ? detector->timing : TrtTiming{}; }
namespace saga {
int trt_create(const char* path) { return trt_create(file_paths::wide(path ? path : "", CP_ACP).c_str()); }
int trt_create(const wchar_t* path) { trt_destroy(); return trt_select_cached(path, 0); }
int trt_select_cached(const wchar_t* path, int expectedSize) {
    detector = nullptr;
    try {
        auto found = detectors.find(path);
        if (found == detectors.end()) {
            auto value = std::make_unique<Detector>();
            value->load(file_paths::io(path));
            if (expectedSize && value->shape != cv::Size(expectedSize, expectedSize))
                throw std::runtime_error("TensorRT input dimensions do not match the numeric model filename");
            found = detectors.emplace(path, std::move(value)).first;
        }
        if (expectedSize && found->second->shape != cv::Size(expectedSize, expectedSize))
            throw std::runtime_error("Cached TensorRT input dimensions do not match the requested size");
        detector = found->second.get(); lastError.clear(); return 0;
    } catch (const std::exception& e) { lastError = e.what(); return -1; }
}
void trt_destroy() { detector = nullptr; detectors.clear(); }
const char* trt_last_error() { return lastError.c_str(); }
int trt_detect(const unsigned char* data, int size, float conf, float iou, DetectObject* out) {
    if (!data || size < 1 || !out) { lastError = "Invalid TensorRT encoded image or result buffer"; return -1; }
    try { cv::Mat image;
        encoded_image::BgrView view;
        if (encoded_image::topDownBgr(data, static_cast<size_t>(size), view))
            image = cv::Mat(view.height, view.width, CV_8UC3, const_cast<unsigned char*>(data + view.offset), view.stride);
        if (image.empty()) image = cv::imdecode(cv::Mat(1, size, CV_8UC1, const_cast<unsigned char*>(data)), cv::IMREAD_COLOR);
        if (image.empty()) { lastError = "Cannot decode TensorRT input image"; return -2; }
        return trtDetectBgr(image.data, image.cols, image.rows, image.step, conf, iou, out);
    } catch (const std::exception& e) { lastError = e.what(); return -1; }
}
}
int trtDetectBgr(const unsigned char* pixels, int w, int h, size_t stride, float conf, float iou, DetectObject* out) {
    if (!detector || !pixels || !out || w < 1 || h < 1 || stride < size_t(w) * 3) { lastError = "TensorRT is not ready or the input frame is invalid"; return -1; }
    try { return detector->detect(cv::Mat(h, w, CV_8UC3, const_cast<unsigned char*>(pixels), stride), conf, iou, out); }
    catch (const std::exception& e) { lastError = e.what(); return -1; }
}
