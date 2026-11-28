// Production movement consumer with in-memory device stubs only.
#include "../src/Aim.cpp"
#include <cassert>
#include <iostream>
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
void makcuMove(float x, float y) {
    ++sent;
    assert(x == 10 && y == 20);
    if (publishDuringMove) {
        EnterCriticalSection(&g_moveLock);
        g.moveDx = 30; g.moveDy = 40;
        LeaveCriticalSection(&g_moveLock);
        aimMoveOnce(); // A second consumer cannot send concurrently.
    }
}
void trajMove3(float x, float y) { lastTrajectorySteps=3; makcuMove(x, y); }
void trajMove5(float x, float y) { lastTrajectorySteps=5; makcuMove(x, y); }
void trajMove10(float x, float y) { lastTrajectorySteps=10; makcuMove(x, y); }
static void publish() {
    g.moveDx = 10; g.moveDy = 20;
    g.moveEpoch = g.inferenceEpoch;
    g.moveFrameTime = nowMs();
    g.moveProfileToken = g.aimProfiles.token();
}
int main() {
    InitializeCriticalSection(&g_moveLock); InitializeCriticalSection(&g_drawLock);
    auto settings = g.settings.snapshot(); settings.delayFreq = 0; settings.moveDelay = 1;
    g.settings.replace(settings); g.aimKeyDown = true;
    g.boostMovesRemaining = 2;
    publish(); publishDuringMove = true; aimMoveOnce();
    assert(sent == 1 && g.moveDx == 30 && g.moveDy == 40);
    assert(g.moveDispatchSequence==1 && g.boostMovesRemaining==1);
    assert(g.moveDispatchedX==10 && g.moveDispatchedY==20);
    publishDuringMove = false; publish(); g_lastFrameTime = 0; aimMoveOnce();
    assert(sent == 1 && g.moveDx == 0);
    g_lastFrameTime = 1000; publish(); ++g.inferenceEpoch; aimMoveOnce(); assert(sent == 1);
    publish(); g.moveFrameTime = 0; aimMoveOnce(); assert(sent == 1); // Capture live, inference stalled.
    publish(); inferPause(true); inferPause(false); aimMoveOnce(); assert(sent == 1);
    publish(); g.moveProfileToken = 0; aimMoveOnce(); assert(sent == 1);
    publish(); aimMoveOnce(); aimMoveOnce(); assert(sent == 2);
    assert(g.moveDispatchSequence==2 && g.boostMovesRemaining==0); // Count only a valid nonzero trajectory.
    assert(g.moveDispatchedX==20 && g.moveDispatchedY==40);
    settings.moveDelay = 5; settings.delayFreq = 200;
    g.settings.replace(settings); g.delayStarted = true;
    publish(); aimMoveOnce();
    assert(sent == 2 && g.moveDx == 10); // User-configured interval retains the latest frame.
    settings.delayFreq = 0; g.settings.replace(settings); aimMoveOnce();
    assert(sent == 3 && lastTrajectorySteps == 5 && g.moveDispatchSequence == 3 && g.boostMovesRemaining == 0);
    publish(); g.aimKeyDown = false; aimMoveOnce(); g.aimKeyDown = true;
    assert(sent == 3 && g.moveDx == 0);
    publish(); clearPendingMove(); aimMoveOnce(); // Empty detection retains no pending motion.
    assert(sent == 3 && g.moveDispatchSequence == 3);
    for (int steps : {3, 10}) {
        settings.moveDelay = steps; g.settings.replace(settings);
        publish(); aimMoveOnce(); aimMoveOnce();
        assert(lastTrajectorySteps == steps);
    }
    assert(sent == 5 && g.moveDispatchSequence == 5);
    assert(g.moveDispatchedX == 50 && g.moveDispatchedY == 100);
    g.triggerEpoch = g.inferenceEpoch.load(); g.triggerFire = g.triggerDown = true;
    g.resultFrameTime = 0; g.running = true; triggerThread();
    assert(presses == 0 && releases == 0);
    g.resultFrameTime = 1000; g.running = true; triggerThread();
    assert(presses == 1 && releases == 1);
    DeleteCriticalSection(&g_moveLock); DeleteCriticalSection(&g_drawLock);
    std::cout << "PASS movement consume-before-I/O, concurrent consumer, stale frame, pause and engine/profile invalidation\n";
}
