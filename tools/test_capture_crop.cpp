// Production manual crop transaction with synthetic frames and isolated INI.
// No camera, inference, input transport or application startup is opened.
#include "../src/Capture.cpp"
#include <cassert>
#include <functional>
#include <iostream>
#include <stdexcept>
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "user32.lib")

AppState g;
CRITICAL_SECTION g_frameLock;
CONDITION_VARIABLE g_publishedFrameReady = CONDITION_VARIABLE_INIT;
std::vector<unsigned char> g_frame;
long long g_frameSeq = 0;
std::atomic<long long> g_lastFrameTime{0}, g_nowMs{0};
static int target = 320, requests = 0, rollbacks = 0, frameCalls = 0;
static bool reject = false, timeoutFrames = false;
static std::function<void()> duringAcquire;
namespace saga { void set_capture_log(void (*)(const char*)) { std::abort(); } }
namespace runtime_log { void write(const char*, ...) {} }
void canvasDrawCapture(const CaptureFrame&) { std::abort(); }
void canvasDraw(const std::vector<unsigned char>&) { std::abort(); }
void RunTimer::start() { std::abort(); }
double RunTimer::ms() const { std::abort(); }
std::string ansiToUtf8(const std::string&) { std::abort(); }
void optThread() { std::abort(); }
bool sagaSetCapture(const char*, int, int, const char*, int, int, std::string&) { std::abort(); }
void uiSetShowImg(bool) { std::abort(); }
bool captureIsRunning() { std::abort(); }
bool captureWaitSequence(unsigned long long&, unsigned) { std::abort(); }
long long nowMs() { return GetTickCount64(); }
void sleepMs(int) { std::abort(); }
void inferPause(bool paused) {
    g.inferPaused = paused;
    if (paused) ++g.inferenceEpoch;
}
bool captureSetCrop(int size) {
    ++requests;
    if (reject) return false;
    target = size;
    return true;
}
int captureSetRegion(int width, int height) {
    assert(width == 320 && height == 320);
    ++rollbacks;
    target = height;
    return width;
}
bool captureAcquire(CaptureFrame& frame, unsigned long long& sequence, unsigned timeout) {
    if (!timeout) { sequence = 10; return true; }
    assert(g.inferPaused && g.imgSize == 320 && g.manualCropSize == 320);
    assert(file_paths::profileInt("默认", "组合框_视频大小", -1,
        (g.runDir / L"配置保存.ini").c_str()) == 5);
    if (duringAcquire) { auto callback = std::move(duringAcquire); callback(); }
    if (timeoutFrames) { Sleep(timeout); return false; }
    ++sequence;
    // A new sequence alone cannot prove the new crop has reached the stream.
    frame.width = frame.height = ++frameCalls == 1 ? 320 : target;
    return true;
}

int main() {
    g.runDir = file_paths::executableDirectory() /
        (L"manual-crop-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    assert(std::filesystem::create_directory(g.runDir));
    const auto ini = g.runDir / L"配置保存.ini";
    const auto reset = [&] {
        g.running = true; g.captureRunning = true; g.inferPaused = false;
        g.adaptiveCapture = g.fullScreenSearch = false;
        g.imgSize = g.imgWidth = g.manualCropSize = 320;
        target = 320; requests = rollbacks = frameCalls = 0;
        reject = timeoutFrames = false; duringAcquire = {};
        assert(file_paths::writeProfile("默认", "组合框_视频大小", "5", ini.c_str()));
    };
    const auto unchanged = [&] {
        assert(g.imgSize == 320 && g.imgWidth == 320 && g.manualCropSize == 320);
        assert(file_paths::profileInt("默认", "组合框_视频大小", -1, ini.c_str()) == 5);
        assert(!g.inferPaused && target == 320);
    };

    reset();
    assert(applyCropSize(416));
    assert(requests == 1 && !rollbacks && frameCalls == 2 && !g.inferPaused);
    assert(g.imgSize == 416 && g.imgWidth == 416 && g.manualCropSize == 416);
    assert(file_paths::profileInt("默认", "组合框_视频大小", -1, ini.c_str()) == 8);

    reset(); reject = true;
    assert(!applyCropSize(416) && requests == 1 && !rollbacks); unchanged();

    reset(); timeoutFrames = true;
    assert(!applyCropSize(416) && rollbacks == 1); unchanged();

    reset();
    duringAcquire = [] { std::lock_guard guard(g.modelMutex); g.modelName = "changed"; ++g.inferenceEpoch; };
    assert(!applyCropSize(416) && rollbacks == 1); unchanged();

    reset();
    duringAcquire = [] { std::lock_guard guard(g.modelMutex); g.fullScreenSearch = true; ++g.inferenceEpoch; };
    assert(!applyCropSize(416) && rollbacks == 1); unchanged();

    reset();
    duringAcquire = [] { std::lock_guard guard(g.modelMutex); g.engine = 2; ++g.inferenceEpoch; };
    assert(!applyCropSize(416) && rollbacks == 1); unchanged();

    reset(); duringAcquire = [] { g.running = false; };
    assert(!applyCropSize(416) && rollbacks == 1); unchanged();

    reset(); duringAcquire = [] { throw std::runtime_error("injected frame failure"); };
    bool threw = false;
    try { applyCropSize(416); } catch (const std::runtime_error&) { threw = true; }
    assert(threw && rollbacks == 1); unchanged();

    reset();
    assert(SetFileAttributesW(ini.c_str(), FILE_ATTRIBUTE_READONLY));
    assert(!applyCropSize(416) && rollbacks == 1); unchanged();
    assert(SetFileAttributesW(ini.c_str(), FILE_ATTRIBUTE_NORMAL));

    reset(); g.captureRunning = false; g.inferPaused = true;
    assert(applyCropSize(416) && !requests && g.inferPaused && g.manualCropSize == 416);
    assert(file_paths::profileInt("默认", "组合框_视频大小", -1, ini.c_str()) == 8);

    reset(); g.adaptiveCapture = true;
    assert(!applyCropSize(416) && !requests); unchanged();
    reset(); assert(!applyCropSize(159) && !applyCropSize(641) && !requests); unchanged();
    reset(); assert(applyCropSize(320) && !requests); unchanged();
    std::filesystem::remove_all(g.runDir);
    std::cout << "PASS manual crop: unchanged source graph, exact new dimensions, stale frame rejection, INI persistence, timeout/rejection/write failure rollback, model/full-screen cancellation and prior pause state\n";
}
