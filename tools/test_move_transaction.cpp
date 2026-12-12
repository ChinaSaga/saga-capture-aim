// Production movement consumer with in-memory device stubs only.
#include "../src/Aim.cpp"
#include "../src/TrajectorySteps.h"
#include <cassert>
#include <functional>
#include <iostream>
#include <semaphore>
#include <thread>
#include <mmsystem.h>
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "user32.lib")
AppState g;
bool uiModelError(const std::wstring&) { std::abort(); }
CRITICAL_SECTION g_moveLock, g_drawLock;
CRITICAL_SECTION g_frameLock;
CONDITION_VARIABLE g_publishedFrameReady = CONDITION_VARIABLE_INIT;
std::vector<unsigned char> g_frame;
long long g_frameSeq = 0;
std::atomic<long long> g_lastFrameTime{1000};
void sleepMs(int) { g.running = false; }
void optThread() {}
int truncToInt(double) { std::abort(); }
int roundToInt(double) { std::abort(); }
int randInt(int, int) { return 0; }
bool fileExists(const std::filesystem::path&) { std::abort(); }
std::string utf8ToAnsi(const std::string&) { std::abort(); }
int presses = 0, releases = 0;
void makcuDown(int) { ++presses; }
void makcuUp(int) { ++releases; }
bool captureAcquire(CaptureFrame&, unsigned long long&, unsigned) { std::abort(); }
bool captureSetCrop(int) { std::abort(); }
int captureSetRegion(int, int) { std::abort(); }
int ncnnDetectBgr(const unsigned char*, int, int, size_t, float, float, DetectObject*) { std::abort(); }
int onnxDetectBgr(const unsigned char*, int, int, size_t, float, float, DetectObject*) { std::abort(); }
int trtDetectBgr(const unsigned char*, int, int, size_t, float, float, DetectObject*) { std::abort(); }
int sagaNcnnCreate(const wchar_t*, const wchar_t*, int, int) { std::abort(); }
int sagaOnnxCreate(const wchar_t*, const wchar_t*, bool) { std::abort(); }
int sagaNcnnDetect(const unsigned char*, int, float, float, DetectObject*) { std::abort(); }
int sagaOnnxDetect(const unsigned char*, int, float, float, DetectObject*) { std::abort(); }
TrtTiming trtLastTiming() { std::abort(); }
namespace runtime_log { void write(const char*, ...) { std::abort(); } }
namespace saga {
int ncnn_select_cached(const wchar_t*, const wchar_t*, int, int, int) { std::abort(); }
int onnx_select_cached(const wchar_t*, const wchar_t*, bool, int) { std::abort(); }
int trt_select_cached(const wchar_t*, int) { std::abort(); }
void ncnn_destroy() { std::abort(); } void onnx_destroy() { std::abort(); } void trt_destroy() { std::abort(); }
const char* ncnn_last_error() { std::abort(); } const char* onnx_last_error() { std::abort(); } const char* trt_last_error() { std::abort(); }
int trt_create(const wchar_t*) { std::abort(); }
int trt_detect(const unsigned char*, int, float, float, DetectObject*) { std::abort(); }
}
long long nowMs() { return 1000; }
void RunTimer::start() {}
double RunTimer::ms() const { return 0; }
double round2(double value) { return value; }
int sent = 0;
int lastTrajectorySteps = 0;
bool publishDuringMove = false;
float lastX = 0, lastY = 0;
bool deferPacket = false;
static std::function<POINT(float,float,std::uint64_t)> simulateDevice;
POINT moveWithSteps(float x, float y, int steps, float, float, float, std::uint64_t generation) {
    if (simulateDevice) return simulateDevice(x,y,generation);
    assert(generation == g.moveGeneration);
    if (deferPacket) return {};
    lastTrajectorySteps = steps;
    lastX = x; lastY = y;
    ++sent;
    if (publishDuringMove) {
        publishMove({30,40}, 1., g.aimProfiles.token(), g.inferenceEpoch.load(), nowMs(), true);
    }
    return {static_cast<LONG>(x), static_cast<LONG>(y)};
}
static void publish() {
    g.moveDx = 10; g.moveDy = 20;
    g.moveEpoch = g.inferenceEpoch;
    g.moveFrameTime = nowMs();
    g.moveProfileToken = g.aimProfiles.token();
}
static void workerTest(bool measure) {
    using namespace std::chrono_literals;
    clearPendingMove();
    auto settings = g.settings.snapshot();
    settings.delayFreq = 0;
    g.settings.replace(settings);
    g.running = g.aimKeyDown = true;
    const auto token = g.aimProfiles.token(), epoch = g.inferenceEpoch.load();
    const auto send = [&](double x, double y, bool same = true) {
        publishMove({x,y},1.,token,epoch,1000,same);
    };
    std::binary_semaphore arrived(0), resume(0);
    if (measure) {
        const bool timer = timeBeginPeriod(1) == TIMERR_NOERROR;
        double received = 0;
        simulateDevice = [&](float x, float y, std::uint64_t) -> POINT {
            received = frameClockMs();
            arrived.release();
            return {LONG(x),LONG(y)};
        };
        std::thread worker(mouseMoveThread);
        std::vector<double> samples;
        for (int i = 0; i < 520; ++i) {
            Sleep(3);
            const auto until = frameClockMs() + (i*37%100)*.01;
            while (frameClockMs() < until) _mm_pause();
            const double start = frameClockMs();
            send(10,20);
            assert(arrived.try_acquire_for(2s));
            if (i >= 20) samples.push_back(received-start);
        }
        std::sort(samples.begin(),samples.end());
        std::cout << "publish_to_stub samples=" << samples.size() << " p50=" << samples[250]
                  << " p95=" << samples[474] << " p99=" << samples[494] << " ms\n";
        if (timer) timeEndPeriod(1);
        g.stopWorkers();
        worker.join();
        simulateDevice = {};
        return;
    }
    // A missed single count can carry into the next live observation of
    // the same target, but must not cross a target change.
    for (bool same : {true, false}) {
        simulateDevice = [&](float, float, std::uint64_t generation) -> POINT {
            send(.25,0,same);
            assert(generation != g.moveGeneration);
            return {};
        };
        send(1,0,false);
        consumeMovement(g.settings.snapshot());
        assert(counts.remainder.x == (same ? 1. : 0.));
    }
    clearPendingMove();
    send(10,20);
    const auto invalidated = g.moveGeneration.load();
    send(0,0);
    assert(invalidated != g.moveGeneration && g.moveDx == 0 && g.moveDy == 0);
    // Let the first segment enter the device, then publish two replacements
    // while the sender is blocked. Only the last pair may be consumed.
    const auto before = g.moveDispatchSequence.load();
    const auto startX = g.moveDispatchedX, startY = g.moveDispatchedY;
    int calls = 0;
    const auto producer = std::this_thread::get_id();
    simulateDevice = [&](float x, float y, std::uint64_t generation) -> POINT {
        assert(std::this_thread::get_id() != producer);
        ++calls;
        if (calls == 1) {
            assert(x == 12 && y == 8);
            float curve[20]{};
            trajectory_steps::prepare(x,y,curve,1.f,false);
            int steps = 0;
            const auto actual = trajectory_steps::emit(x,y,curve,4,[&](int dx,int dy) {
                if (generation != g.moveGeneration) return false;
                assert(++steps == 1 && dx == 3 && dy == 2);
                arrived.release();
                assert(resume.try_acquire_for(2s));
                return true;
            },[] {});
            assert(actual.x == 3 && actual.y == 2);
            return {actual.x,actual.y};
        }
        assert(calls == 2 && x == -7 && y == 6);
        arrived.release();
        return {LONG(x),LONG(y)};
    };
    send(12,8,false); // Publication before the consumer starts.
    assert(calls == 0);
    std::thread worker(mouseMoveThread);
    assert(arrived.try_acquire_for(2s));
    send(40,30);
    send(-7,6);
    const auto latest = g.moveGeneration.load();
    publishMove({80,90},1.,token,epoch-1,1000,false);
    publishMove({80,90},1.,token+1,epoch,1000,false);
    assert(g.moveGeneration == latest);
    resume.release();
    assert(arrived.try_acquire_for(2s));
    g.stopWorkers();
    worker.join();
    simulateDevice = {};
    assert(calls == 2 && g.moveDispatchSequence == before + 2);
    assert(g.moveDispatchedX == startX + 3 - 7 && g.moveDispatchedY == startY + 2 + 6);
    assert(g.moveDx == 0 && g.moveDy == 0);
    std::cout << "PASS worker wake, old frame revocation, partial send accounting, latest pair only and shutdown\n";
}
int main(int argc, char** argv) {
    InitializeCriticalSection(&g_moveLock); InitializeCriticalSection(&g_drawLock);
    if (argc == 2 && std::string_view(argv[1]) == "--latency") {
        workerTest(true);
        DeleteCriticalSection(&g_moveLock); DeleteCriticalSection(&g_drawLock);
        return 0;
    }
    auto settings = g.settings.snapshot(); settings.delayFreq = 0; settings.moveDelay = 6;
    g.settings.replace(settings); g.aimKeyDown = true;
    publish(); publishDuringMove = true; consumeMovement(g.settings.snapshot());
    assert(sent == 1 && g.moveDx == 30 && g.moveDy == 40);
    assert(g.moveDispatchSequence==1);
    assert(g.moveDispatchedX==10 && g.moveDispatchedY==20);
    publishDuringMove = false; publish(); g_lastFrameTime = 0; consumeMovement(g.settings.snapshot());
    assert(sent == 1 && g.moveDx == 0);
    g_lastFrameTime = 1000; publish(); ++g.inferenceEpoch; consumeMovement(g.settings.snapshot()); assert(sent == 1);
    publish(); g.moveFrameTime = 0; consumeMovement(g.settings.snapshot()); assert(sent == 1); // Capture live, inference stalled.
    publish(); inferPause(true); inferPause(false); consumeMovement(g.settings.snapshot()); assert(sent == 1);
    publish(); g.moveProfileToken = 0; consumeMovement(g.settings.snapshot()); assert(sent == 1);
    publish(); consumeMovement(g.settings.snapshot()); consumeMovement(g.settings.snapshot()); assert(sent == 2);
    assert(g.moveDispatchSequence==2); // Count only a valid nonzero trajectory.
    assert(g.moveDispatchedX==20 && g.moveDispatchedY==40);
    settings.moveDelay = 4; settings.delayFreq = 200;
    g.settings.replace(settings); g.delayStarted = true;
    publish(); consumeMovement(g.settings.snapshot());
    assert(sent == 2 && g.moveDx == 10); // User-configured interval retains the latest frame.
    settings.delayFreq = 0; g.settings.replace(settings); consumeMovement(g.settings.snapshot());
    assert(sent == 3 && lastTrajectorySteps == 4 && g.moveDispatchSequence == 3);
    publish(); g.aimKeyDown = false; consumeMovement(g.settings.snapshot()); g.aimKeyDown = true;
    assert(sent == 3 && g.moveDx == 0);
    publish(); clearPendingMove(); consumeMovement(g.settings.snapshot()); // Empty detection retains no pending motion.
    assert(sent == 3 && g.moveDispatchSequence == 3);
    for (int steps : {2, 6}) {
        settings.moveDelay = steps; g.settings.replace(settings);
        publish(); consumeMovement(g.settings.snapshot()); consumeMovement(g.settings.snapshot());
        assert(lastTrajectorySteps == steps);
    }
    assert(sent == 5 && g.moveDispatchSequence == 5);
    assert(g.moveDispatchedX == 50 && g.moveDispatchedY == 100);
    const auto smallMove = [] {
        publish();
        g.moveDx = .25; g.moveDy = -.25;
        consumeMovement(g.settings.snapshot());
    };
    clearPendingMove();
    for (int i = 0; i < 8; ++i) smallMove();
    assert(sent == 7 && lastX == 1 && lastY == -1);
    assert(g.moveDispatchedX == 52 && g.moveDispatchedY == 98);
    smallMove(); smallMove();
    clearPendingMove();
    smallMove();
    assert(sent == 7); // A new target must not inherit half a count.
    clearPendingMove();
    deferPacket = true;
    for (int i = 0; i < 4; ++i) smallMove();
    assert(sent == 7 && g.moveDispatchedX == 52);
    deferPacket = false;
    smallMove();
    assert(sent == 8 && g.moveDispatchedX == 53);
    clearPendingMove();
    publish(); g.moveDx = 300; g.moveDy = 400;
    consumeMovement(g.settings.snapshot());
    assert(sent == 9 && lastX == 300 && lastY == 400); // Dispatch the computed distance in full.
    g.triggerEpoch = g.inferenceEpoch.load(); g.triggerFire = g.triggerDown = true;
    g.resultFrameTime = 0; g.running = true; triggerThread();
    assert(presses == 0 && releases == 0);
    g.resultFrameTime = 1000; g.running = true; triggerThread();
    assert(presses == 1 && releases == 1);
    workerTest(false);
    DeleteCriticalSection(&g_moveLock); DeleteCriticalSection(&g_drawLock);
    std::cout << "PASS standalone movement worker, publication during I/O, stale frame, pause and engine/profile invalidation\n";
}
