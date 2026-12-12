// Build using tools/benchmark_pipeline.ps1. No application UI or input devices.
#define NOMINMAX
#include "Inference.h"
#include "../src/GpuPerformance.h"
#include <opencv2/imgcodecs.hpp>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <stdexcept>

namespace fs = std::filesystem;
struct Samples {
    std::vector<double> data;
    void print(const char* label) {
        if (data.empty()) return;
        std::sort(data.begin(), data.end());
        const auto n = data.size();
        std::printf("%s mean=%.5f p50=%.5f p95=%.5f p99=%.5f ms\n", label,
            std::accumulate(data.begin(), data.end(), 0.) / n,
            data[n/2], data[(n-1)*95/100], data[(n-1)*99/100]);
    }
};
struct Model {
    int (*detect)(const unsigned char*, int, int, size_t, float, float, DetectObject*) = nullptr;
    void (*destroy)() = nullptr;
    const char* (*error)() = nullptr;
    void load(fs::path path) {
        int result = -1;
        if (path.extension() == L".param") {
            auto bin = path;
            bin.replace_extension(L".bin");
            detect = ncnnDetectBgr; destroy = saga::ncnn_destroy; error = saga::ncnn_last_error;
            result = saga::ncnn_create(path.c_str(), bin.c_str(), 1, 0);
        } else if (path.extension() == L".onnx") {
            detect = onnxDetectBgr; destroy = saga::onnx_destroy; error = saga::onnx_last_error;
            result = saga::onnx_create(path.c_str(), L"", true);
        } else if (path.extension() == L".trt") {
            detect = trtDetectBgr; destroy = saga::trt_destroy; error = saga::trt_last_error;
            result = saga::trt_create(path.c_str());
        } else throw std::runtime_error("Expected .param, .onnx or .trt");
        if (result) throw std::runtime_error(error());
    }
    ~Model() { if (destroy) destroy(); }
};
struct StopCapture {
    ~StopCapture() { saga::setcjk_ex(nullptr, 0, 0, nullptr, 0, 0); }
};
int wmain(int argc, wchar_t** argv) try {
    if (argc < 4) {
        std::puts("benchmark_pipeline MODEL SIZE SECONDS [DEVICE | replay IMAGE_DIR COUNT OUTPUT | cached IMAGE_DIR COUNT]");
        return 2;
    }
    const int size = std::stoi(argv[2]), seconds = std::stoi(argv[3]);
    if (size < 1 || size > 640 || seconds < 1 || seconds > 3600) return 2;
    std::printf("Windows GPU scheduling class=%d\n",gpu_performance::prioritizeProcess());
    Model model;
    model.load(argv[1]);
    DetectObject results[99]{};
    Samples conversion, dispatch, inference, pipeline, preprocess, gpu, wait, submit, post;
    const bool cached = argc == 7 && std::wstring(argv[4]) == L"cached";
    if (cached || (argc == 8 && std::wstring(argv[4]) == L"replay")) {
        const int count = std::stoi(argv[6]);
        std::vector<fs::path> paths;
        for (const auto& f : fs::directory_iterator(argv[5]))
            if (f.is_regular_file() && (f.path().extension() == L".jpg" || f.path().extension() == L".png"))
                paths.push_back(f.path());
        if (count < 1 || size_t(count) > paths.size()) return 2;
        std::sort(paths.begin(), paths.end());
        std::vector<cv::Mat> frames;
        std::ofstream out;
        if (!cached) {
            out.exceptions(std::ios::failbit | std::ios::badbit);
            out.open(fs::path(argv[7]), std::ios::binary);
        }
        long long boxes = 0;
        for (int i = 0; i < count; ++i) {
            std::ifstream file(paths[i*(paths.size()-1)/(std::max)(1,count-1)], std::ios::binary);
            std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(file)), {});
            cv::Mat image = cv::imdecode(bytes, cv::IMREAD_COLOR);
            if (image.empty()) throw std::runtime_error("Decode failed");
            const int w = (std::min)(image.cols, size), h = (std::min)(image.rows, size);
            const auto roi = image(cv::Rect((image.cols-w)/2,(image.rows-h)/2,w,h));
            if (cached) {
                frames.push_back(roi.clone());
                continue;
            }
            const double start = frameClockMs();
            const int n = model.detect(roi.data,w,h,roi.step,.25f,.45f,results);
            if (n < 0 || n > 99) throw std::runtime_error(model.error());
            inference.data.push_back(frameClockMs()-start);
            boxes += n;
            out.write(reinterpret_cast<const char*>(&n), sizeof(n));
            out.write(reinterpret_cast<const char*>(results), n*sizeof(*results));
        }
        if (cached) {
            // No disk access, decoding or rate limiter in the timed loop.
            auto run = [&](size_t i) {
                const auto& roi = frames[i%frames.size()];
                const int n = model.detect(roi.data,roi.cols,roi.rows,roi.step,.25f,.45f,results);
                if (n < 0 || n > 99) throw std::runtime_error(model.error());
            };
            for (int i = 0; i < 150; ++i) run(i);
            const double start = frameClockMs();
            double now = start;
            do {
                run(inference.data.size());
                const double end = frameClockMs();
                inference.data.push_back(end-now);
                now = end;
            } while (now-start < seconds*1000.);
            std::printf("size=%d images=%d frames=%zu fps=%.3f\n",size,count,inference.data.size(),
                inference.data.size()*1000./(now-start));
            inference.print("inference");
            return 0;
        }
        out.close();
        std::printf("images=%d boxes=%lld\n", count, boxes);
        inference.print("inference");
        return 0;
    }
    if (argc > 5) return 2;
    const auto device = argc > 4 ? fs::path(argv[4]).u8string() : u8"Live Gamer Ultra 2.1-Video";
    StopCapture stop;
    const auto status = saga::setcjk_ex(reinterpret_cast<const char*>(device.c_str()),1920,1080,"NV12",240,size);
    if (std::strcmp(status,"成功")) throw std::runtime_error(status);
    unsigned long long seq = 0;
    auto run = [&](bool sample) {
        CaptureFrame frame;
        if (!captureAcquire(frame,seq,2000)) throw std::runtime_error("No new capture frame");
        const double acquired = frameClockMs();
        const int n = model.detect(frame.bmp+54,frame.width,frame.height,frame.stride,.25f,.45f,results);
        const double finish = frameClockMs();
        if (n < 0 || n > 99) throw std::runtime_error(model.error());
        if (sample) {
            conversion.data.push_back(frame.timestampMs-frame.callbackMs);
            dispatch.data.push_back(acquired-frame.timestampMs);
            inference.data.push_back(finish-acquired);
            pipeline.data.push_back(finish-frame.callbackMs);
            if (model.detect == trtDetectBgr) {
                const auto t = trtLastTiming();
                if (t.gpuMs > 0) {
                    preprocess.data.push_back(t.preprocessMs);
                    gpu.data.push_back(t.gpuMs);
                    submit.data.push_back(t.submitMs);
                    wait.data.push_back(t.waitMs);
                    post.data.push_back(t.postprocessMs);
                }
            }
        }
    };
    for (int i = 0; i < 150; ++i) run(false);
    const auto initial = seq;
    const double start = frameClockMs();
    while (frameClockMs() - start < seconds*1000.) run(true);
    const double elapsed = frameClockMs()-start;
    captureWaitSequence(seq,0);
    const auto count = pipeline.data.size();
    std::printf("size=%d frames=%zu skipped=%llu fps=%.3f\n", size,count,seq-initial-count,count*1000./elapsed);
    conversion.print("callback_to_publish");
    dispatch.print("publish_to_acquire");
    inference.print("inference");
    pipeline.print("callback_to_result");
    preprocess.print("trt_pre");
    submit.print("trt_submit");
    wait.print("trt_wait");
    post.print("trt_post");
    gpu.print("trt_gpu");
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL: %s\n", e.what());
    return 1;
}
