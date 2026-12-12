#include "StartupSession.h"
#include "App.h"
#include "Inference.h"
#include "UdpFrameAssembler.h"
#include <limits>
#include "RuntimeLog.h"
#include "ModelFiles.h"
#include "Screenshot.h"


#include <chrono>
#include <opencv2/imgcodecs.hpp>

static std::mutex g_captureStartLock;
static std::once_flag g_captureStatisticsThread;
// Start and completion each advance the generation under g_frameLock.
// An odd generation means the local graph is changing.
static std::atomic<unsigned long long> g_captureSourceGeneration{0};


// ============================================================================
//  从字节集取图片宽度（BMP 直接读头，JPEG 扫 SOF 标记）
// ============================================================================
static int imageWidth(const std::vector<unsigned char>& d)
{
    if (d.size() >= 54 && d[0] == 'B' && d[1] == 'M')
    {
        int w = 0;
        std::memcpy(&w, &d[18], 4);
        return w > 0 && w <= 32768 ? w : 0;
    }
    if (d.size() > 4 && d[0] == 0xFF && d[1] == 0xD8)
    {
        size_t i = 2;
        while (i + 9 < d.size())
        {
            if (d[i] != 0xFF) { ++i; continue; }
            unsigned char m = d[i + 1];
            if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) { i += 2; continue; }
            size_t len = ((size_t)d[i + 2] << 8) | d[i + 3];
            if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC)
            {
                return ((int)d[i + 7] << 8) | d[i + 8];     // SOF: height(2) width(2)
            }
            if (len < 2) break;
            i += 2 + len;
        }
    }
    return 0;
}

// ============================================================================
//  线程_死循环采集图片（本机采集卡）
// ============================================================================
void frameThreadCapture()
{
    optThread();
    RunTimer timer;
    timer.start();
    int count = 0;
    unsigned long long sequence = 0;
    while (g.running.load())
    {
        // Publication rechecks both values under g_frameLock after the wait.
        const auto generation = g_captureSourceGeneration.load(std::memory_order_acquire);
        const bool local = g.captureRunning && !(generation & 1u);
        if (!local) {
            timer.start();
            count = 0;
            sleepMs(20);
            continue;
        }
        if (captureWaitSequence(sequence, 50))
        {
            EnterCriticalSection(&g_frameLock);
            const bool current = g.captureRunning && generation == g_captureSourceGeneration.load(std::memory_order_relaxed);
            if (current) {
                ++g_frameSeq;
                g_lastFrameTime = nowMs();
                ++count;
            }
            LeaveCriticalSection(&g_frameLock);
            if (current) WakeAllConditionVariable(&g_publishedFrameReady);
        }
        const double elapsed = timer.ms();
        if (elapsed >= 1000.0)
        {
            EnterCriticalSection(&g_frameLock);
            if (g.captureRunning && generation == g_captureSourceGeneration.load(std::memory_order_relaxed))
                g.frameFps = (int)std::round(count * 1000.0 / elapsed);
            LeaveCriticalSection(&g_frameLock);
            timer.start();
            count = 0;
        }
    }
}

// ============================================================================
//  程_udp接收（双机模式）
// ============================================================================
void frameThreadUdp()
{
    optThread();                 // S_优化_Thread
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return;

    SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == INVALID_SOCKET) { WSACleanup(); return; }

    sockaddr_in local;
    std::memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    local.sin_port = htons((u_short)g.shotPort);
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, (sockaddr*)&local, sizeof(local)) != 0)
    {
        closesocket(s);
        WSACleanup();
        return;
    }

    std::vector<unsigned char> buf(4096);
    std::vector<unsigned char> acc;
    UdpFrameAssembler assembler;
    DWORD timeout = 200;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    RunTimer t;
    t.start();
    int count = 0;
    unsigned long long sourceGeneration = 0;

    while (g.running.load())
    {
        sockaddr_in from;
        int fromLen = sizeof(from);
        int len = recvfrom(s, (char*)buf.data(), (int)buf.size(), 0, (sockaddr*)&from, &fromLen);
        if (len < 0) {
            const int error = WSAGetLastError();
            if (error != WSAETIMEDOUT && error != WSAEMSGSIZE && error != WSAECONNRESET) break;
            assembler.reset();
            continue;
        }
        // Ignore packets without contending with publishers. Recheck the
        // generation under their lock when a complete UDP frame is ready.
        const auto generation = g_captureSourceGeneration.load(std::memory_order_acquire);
        if ((generation & 1u) || g.captureRunning) continue;
        if (generation != sourceGeneration) {
            assembler.reset();
            t.start(); count = 0;
            sourceGeneration = generation;
        }
        const std::uint64_t peer = (std::uint64_t(from.sin_addr.s_addr) << 16) | from.sin_port;
        if (assembler.push(buf.data(), static_cast<size_t>(len), peer, GetTickCount64(), acc)) {
            const int width = count == 99 ? imageWidth(acc) : 0;
            EnterCriticalSection(&g_frameLock);
            if (g.captureRunning || generation != g_captureSourceGeneration.load(std::memory_order_relaxed)) {
                LeaveCriticalSection(&g_frameLock);
                assembler.reset();
                continue;
            }
            g_frame.swap(acc);
            ++g_frameSeq;
            g_lastFrameTime = nowMs();
            if (++count >= 100) {
                if (width > 0 && !g.adaptiveCapture && !g.fullScreenSearch) { g.imgSize = width; g.imgWidth = width; }
                const double ms = t.ms();
                if (ms > 0) g.frameFps = (int)std::round(100000.0 / ms);
                t.start(); count = 0;
            }
            LeaveCriticalSection(&g_frameLock);
            WakeAllConditionVariable(&g_publishedFrameReady);
        }
    }

    closesocket(s);
    WSACleanup();
}

// ============================================================================
//  接口_开始采集
//  成功后启动采集线程，并保存到 配置保存.ini 的采集恢复段。
// ============================================================================
bool startCapture(const char* dev, int w, int h, const char* codec, int fps)
{
    std::lock_guard<std::mutex> startLock(g_captureStartLock);
    saga::set_capture_log([](const char* text) { runtime_log::write("[capture] %s", text); });
    std::string name = dev ? dev : "";
    std::string cc = codec ? codec : "";
    const auto ini = g.runDir / L"配置保存.ini";
    const auto modelName = file_paths::wide(g.selectedModelName());
    const bool adaptive = model_files::isGroup(g.modelDirectory(), modelName);

    if (name.empty() || cc.empty() || w <= 0 || h <= 0 || fps <= 0) return false;

    int captureSize = g.imgSize;
    if (adaptive) {
        const int largest = adaptive_capture::largestSize(model_files::groupSizes(g.modelDirectory() / modelName, g.engine.load()));
        if (largest) {
            captureSize = largest;
        }
    } else captureSize = g.fullScreenSearch ? 640 : g.manualCropSize.load();
    // 引擎（原 Saga.dll）以 UTF-8 匹配设备名，所以设备名回传前要 ansiToUtf8。
    // setcjk_ex 现在自行配平 COM 初始化，并会对设备枚举失败返回错误文本。
    std::string nameUtf8 = ansiToUtf8(name);
    std::string res;
    runtime_log::write("[capture] 请求启动：设备=%s，%dx%d@%d，编码=%s，裁剪=%d", name.c_str(), w, h, fps, cc.c_str(), captureSize);
    EnterCriticalSection(&g_frameLock);
    g_captureSourceGeneration.fetch_add(1, std::memory_order_release);
    LeaveCriticalSection(&g_frameLock);
    auto publishState = [&](bool ok) {
        const bool active = ok || captureIsRunning();
        EnterCriticalSection(&g_frameLock);
        g.captureRunning = active;
        if (ok || !active) {
            g_frame.clear();
            g.frameFps = 0;
            g_lastFrameTime = 0;
            ++g_frameSeq;
        }
        if (ok) { g.imgSize = captureSize; g.imgWidth = captureSize; }
        g_captureSourceGeneration.fetch_add(1, std::memory_order_release);
        LeaveCriticalSection(&g_frameLock);
        WakeAllConditionVariable(&g_publishedFrameReady);
    };
    try {
        sagaSetCapture(nameUtf8.c_str(), w, h, cc.c_str(), fps, captureSize, res);
    } catch (...) {
        publishState(false);
        throw;
    }
    publishState(res == "成功");
    runtime_log::write("[capture] 初始化返回：%s", res.c_str());
    // 引擎源码现在与本文件用同一套字符集（执行字符集 GBK）编译，返回值与字面量都是 GBK，
    // 直接比字面量即可（原来引擎是 DLL、用 /utf-8 编，返回值是 UTF-8，所以要 ansiToUtf8("成功")）。
    if (res != "成功") return false;

    g.noConvert = true;
    std::call_once(g_captureStatisticsThread, [] {
        std::thread(frameThreadCapture).detach();
    });

    if (!startup_session::save(ini, {name, cc, w, h, fps}, g.manualCropSize.load()))
        runtime_log::write("[capture] 无法保存启动恢复状态，错误=%lu", GetLastError());

    return true;
}

// ----------------------------------------------------------------------------
//  切换「中心识别范围」（组合框_视频大小）
//  暂停推理，热切换裁剪，确认新尺寸的实际采集帧后保存并提交范围。
// ----------------------------------------------------------------------------
bool applyCropSize(int size)
{
    std::lock_guard<std::mutex> startLock(g_captureStartLock);
    std::unique_lock<std::mutex> selection(g.modelMutex);
    if (g.adaptiveCapture || g.fullScreenSearch) return false;
    if (size < 160 || size > 640) return false;
    if (size == g.imgSize && size == g.manualCropSize) return true;

    const int previous = g.imgSize;
    const int previousWidth = g.imgWidth;
    const bool local = g.captureRunning;
    const auto model = g.modelName;
    const int engine = g.engine;
    struct CropTransition {
        bool paused, restoreCrop;
        int width, height;
        ~CropTransition() {
            if (restoreCrop && !captureSetRegion(width, height))
                runtime_log::write("[capture] 手动范围切换失败且无法恢复裁剪：%dx%d", width, height);
            inferPause(paused);
        }
    } transition{g.inferPaused.load(), false, previousWidth, previous};
    inferPause(true);
    const auto epoch = g.inferenceEpoch.load();
    bool ready = !local;
    if (local) {
        CaptureFrame frame;
        unsigned long long sequence = 0;
        captureAcquire(frame, sequence, 0);
        frame = {};
        if (!captureSetCrop(size)) {
            runtime_log::write("[capture] 采集源拒绝手动裁剪：%dx%d", size, size);
            return false;
        }
        transition.restoreCrop = true;
        selection.unlock();
        const auto deadline = GetTickCount64() + 2000;
        while (g.running && g.inferenceEpoch == epoch && GetTickCount64() < deadline) {
            if (captureAcquire(frame, sequence, 50) && frame.width == size && frame.height == size) {
                ready = true;
                break;
            }
            frame = {};
        }
        frame = {};
        selection.lock();
    }
    const bool current = (!local || g.running) && g.modelName == model && g.engine == engine && g.inferenceEpoch == epoch &&
        !g.adaptiveCapture && !g.fullScreenSearch;
    const auto ini = g.runDir / L"配置保存.ini";
    if (!current) {
        runtime_log::write("[capture] 手动裁剪已取消：模型、模式或运行状态已改变，目标=%d", size);
        return false;
    }
    if (!ready) {
        runtime_log::write("[capture] 等待新裁剪帧超时：目标=%dx%d，等待上限=2000ms", size, size);
        return false;
    }
    if (!file_paths::writeProfile("默认", "组合框_视频大小",
            std::to_string((size - 160) / 32).c_str(), ini.c_str())) {
        runtime_log::write("[capture] 无法保存手动裁剪：目标=%d，错误=%lu", size, GetLastError());
        return false;
    }
    g.imgSize = size;
    g.imgWidth = size;
    g.manualCropSize = size;
    transition.restoreCrop = false;
    return true;
}

// ============================================================================
//  线程_死循环转换图片（画板绘制）
// ============================================================================
void frameThreadRender()
{
    long long renderedSequence = -1;
    unsigned long long renderedCaptureSequence = 0;
    std::vector<unsigned char> local;

    while (g.running.load())
    {
        if (g.showImg.load()) {
            if (g.captureRunning.load()) {
                CaptureFrame frame;
                if (captureAcquire(frame, renderedCaptureSequence, 0))
                    canvasDrawCapture(frame);
            } else {
                local.clear();
                EnterCriticalSection(&g_frameLock);
                if (renderedSequence != g_frameSeq) {
                    local = g_frame;
                    renderedSequence = g_frameSeq;
                }
                LeaveCriticalSection(&g_frameLock);
                if (!local.empty()) canvasDraw(local);
            }
        } else {
            renderedSequence = -1;
            renderedCaptureSequence = 0;
        }
        sleepMs(16);
    }
}

// ============================================================================
//  线程_截图保存（退格键自动截图）
// ============================================================================
template<class Wait>
static void screenshotLoop(Wait wait)
{
    long long lastWrite = 0;
    unsigned long long captureSequence = 0;
    long long udpSequence = -1;
    std::vector<unsigned char> local, jpeg;
    screenshot::Writer writer;
    RuntimeSettingsStore::Reader settings(g.settings);
    while (g.running.load())
    {
        if (!settings.get().autoShot) {
            if (!g.settings.waitUntilAutoShotEnabled()) return;
            continue;
        }
        g.screenshotWake.arm();
        const long long now = nowMs();

        if (g.aimKeyDown.load())
        {
            if (now - g.lastDetectTime < 125 && now - g_lastFrameTime < 125 && now - lastWrite > 80)
            {
                CaptureFrame frame;
                if (g.captureRunning.load()) {
                    captureAcquire(frame, captureSequence, 0);
                    local.clear();
                } else {
                    local.clear();
                    EnterCriticalSection(&g_frameLock);
                    if (udpSequence != g_frameSeq) {
                        local = g_frame;
                        udpSequence = g_frameSeq;
                    }
                    LeaveCriticalSection(&g_frameLock);
                }

                if (frame.owner || !local.empty())
                {
                    g.screenshotWake.cancel();
                    // 原版文件名是 L_时间_取现行时间戳() = 13 位【毫秒】时间戳；
                    // 截图节流是 80ms（每秒最多 ~12 张），秒级文件名会互相覆盖
                    long long ts = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch()).count();
                    const auto model = g.selectedModelName();
                    // The capture lease already contains top-down BGR; preserve
                    // its stride and encode directly, without copying/decoding BMP.
                    try {
                        const bool encoded = screenshot::encode(frame, local, jpeg);
                        // Release the capture slot before disk I/O.
                        frame = {};
                        if (encoded && !writer.save(g.runDir, model, ts, jpeg))
                            OutputDebugStringA("Automatic screenshot: file write failed.\n");
                    } catch (const cv::Exception&) {
                        OutputDebugStringA("Automatic screenshot: JPEG encoding failed.\n");
                    }
                    lastWrite = now;
                }
            }
        }

        // Strict >80 ms stays intact. Do not wake on every detection while
        // throttled. Otherwise a key edge or detection wakes us immediately.
        const auto remaining = lastWrite + 81 - nowMs();
        if (remaining > 0) wait(static_cast<int>(remaining), true);
        else if (g.running) wait(g.aimKeyDown ? 10 : 50, false);
    }
    g.screenshotWake.cancel();
}

void frameThreadShotSave()
{
    screenshotLoop([](int ms, bool throttled) { g.screenshotWake.wait(ms, throttled); });
}

// ============================================================================
//  线程_截图显示（F1 切换）
// ============================================================================
void frameThreadF1()
{
    bool wasDown = false;
    while (g.running.load())
    {
        const SHORT state = GetAsyncKeyState(VK_F1);
        const bool down = (state & 0x8000) != 0;
        if ((down && !wasDown) || (!down && (state & 1))) uiSetShowImg(!g.showImg.load());
        wasDown = down;
        sleepMs(20);
    }
}
