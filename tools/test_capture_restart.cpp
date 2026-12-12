// Exercise the production restart state machine with a fake graph, without devices.
#include "../src/App.h"
#include "../src/Screenshot.h"
#include <cassert>
// Keep Winsock traffic real. Observe the kernel-assigned port and acknowledge
// each datagram once the production receiver has finished processing it.
static std::atomic<unsigned> udpPort{0}, processedPackets{0};
static int fixtureBind(SOCKET socket, const sockaddr* address, int length) {
    assert(address->sa_family == AF_INET && length == sizeof(sockaddr_in));
    auto local = *reinterpret_cast<const sockaddr_in*>(address);
    assert(local.sin_port == 0);
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const int result = bind(socket, reinterpret_cast<const sockaddr*>(&local), length);
    if (result == 0) {
        sockaddr_in bound{}; int size = sizeof(bound);
        assert(getsockname(socket, reinterpret_cast<sockaddr*>(&bound), &size) == 0);
        udpPort = ntohs(bound.sin_port);
    }
    return result;
}
static int fixtureRecv(SOCKET socket, char* data, int capacity, int flags, sockaddr* from, int* length) {
    static thread_local bool received = false;
    if (received) ++processedPackets;
    const int result = recvfrom(socket, data, capacity, flags, from, length);
    received = result >= 0;
    return result;
}
#define bind fixtureBind
#define recvfrom fixtureRecv
#include "../src/Capture.cpp"
#undef recvfrom
#undef bind
#include <set>
#include <stdexcept>
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "ws2_32.lib")

AppState g;
CRITICAL_SECTION g_frameLock;
CONDITION_VARIABLE g_publishedFrameReady = CONDITION_VARIABLE_INIT;
std::vector<unsigned char> g_frame;
long long g_frameSeq = 0;
std::atomic<long long> g_lastFrameTime{0}, g_nowMs{0};
static bool graphRunning = false;
static int outcome = 0;
static std::function<void()> duringGraphOpen;
static std::atomic<unsigned> acquired{0}, sleeping{0};
static std::atomic<bool> holdAcquire{false}, acquireHeld{false};
static std::mutex testMutex;
static std::set<std::thread::id> statisticsThreads;
namespace runtime_log { void write(const char*, ...) {} }
namespace saga { void set_capture_log(void (*)(const char*)) {} }
bool captureIsRunning() { return graphRunning; }
long long nowMs() { return static_cast<long long>(GetTickCount64()); }
void optThread() {}
void RunTimer::start() { m_begin.QuadPart = GetTickCount64(); }
double RunTimer::ms() const { return static_cast<double>(GetTickCount64() - m_begin.QuadPart); }
void inferPause(bool) { std::abort(); }
int captureSetRegion(int, int) { std::abort(); }
void canvasDrawCapture(const CaptureFrame&) { std::abort(); }
void canvasDraw(const std::vector<unsigned char>&) { std::abort(); }
void uiSetShowImg(bool) { std::abort(); }
void sleepMs(int ms) { ++sleeping; Sleep(ms); }
std::string ansiToUtf8(const std::string& value) { return value; }
bool captureAcquire(CaptureFrame&, unsigned long long&, unsigned) { std::abort(); }
bool captureWaitSequence(unsigned long long&, unsigned) {
    { std::lock_guard<std::mutex> lock(testMutex); statisticsThreads.insert(std::this_thread::get_id()); }
    ++acquired;
    if (holdAcquire) {
        acquireHeld = true;
        while (holdAcquire) Sleep(1);
    }
    Sleep(2);
    return true;
}
bool sagaSetCapture(const char*, int, int, const char*, int, int, std::string& result) {
    assert(g_captureSourceGeneration.load() & 1u);
    if (duringGraphOpen) duringGraphOpen();
    if (outcome == 2) { result = "invalid parameters"; return true; }
    graphRunning = false;
    if (outcome == 3) throw std::runtime_error("injected graph failure");
    graphRunning = outcome == 0;
    result = graphRunning ? "成功" : "device unavailable";
    return true;
}
static void waitFor(std::atomic<unsigned>& value, unsigned minimum) {
    const auto deadline = GetTickCount64() + 2000;
    while (value < minimum && GetTickCount64() < deadline) Sleep(1);
    assert(value >= minimum);
}
static void testUdpTransitions() {
    WSADATA wsa{};
    assert(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    SOCKET sender = socket(AF_INET, SOCK_DGRAM, 0);
    assert(sender != INVALID_SOCKET);
    g.shotPort = 0;
    std::thread receiver(frameThreadUdp);
    waitFor(udpPort, 1);
    sockaddr_in loopback{};
    loopback.sin_family = AF_INET;
    loopback.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    loopback.sin_port = htons(static_cast<u_short>(udpPort.load()));
    const auto sendPacket = [&](const std::vector<unsigned char>& packet) {
        const auto expected = processedPackets.load() + 1;
        assert(sendto(sender, reinterpret_cast<const char*>(packet.data()), static_cast<int>(packet.size()),
            0, reinterpret_cast<const sockaddr*>(&loopback), sizeof(loopback)) == static_cast<int>(packet.size()));
        waitFor(processedPackets, expected);
    };
    const auto frame = [] {
        EnterCriticalSection(&g_frameLock);
        auto result = g_frame;
        LeaveCriticalSection(&g_frameLock);
        return result;
    };
    const std::vector<unsigned char> prefix(1472, 0xa1), tail{0xb2, 0xb3};
    sendPacket(tail);
    assert(g.captureRunning && frame().empty());
    outcome = 1;
    assert(!startCapture("lost", 1920, 1080, "NV12", 60));
    sendPacket(prefix);
    assert(frame().empty());
    duringGraphOpen = [&] {
        sendPacket(tail);
        assert(frame().empty());
    };
    outcome = 0;
    assert(startCapture("fake", 1920, 1080, "NV12", 60));
    duringGraphOpen = {};
    sendPacket(prefix);
    sendPacket(tail);
    assert(frame().empty());
    outcome = 1;
    assert(!startCapture("lost", 1920, 1080, "NV12", 60));
    sendPacket(tail);
    assert(frame() == tail); // No fragments carried across either transition.
    sendPacket(prefix);
    sendPacket(tail);
    auto expected = prefix;
    expected.insert(expected.end(), tail.begin(), tail.end());
    assert(frame() == expected);

    g.adaptiveCapture = false; g.fullScreenSearch = false;
    g.imgWidth = 171; g.imgSize = 171;
    std::vector<unsigned char> jpeg;
    assert(cv::imencode(".jpg", cv::Mat(3, 249, CV_8UC3, cv::Scalar(3, 7, 11)), jpeg));
    assert(jpeg.size() < 1472);
    // Two frames above were published in this generation.
    for (int count = 3; count <= 99; ++count) sendPacket(jpeg);
    assert(frame() == jpeg && g.imgWidth == 171 && g.imgSize == 171);
    sendPacket(jpeg);
    assert(g.imgWidth == 249 && g.imgSize == 249 && g.frameFps > 0);
    g.running = false;
    receiver.join();
    closesocket(sender);
    WSACleanup();
}
int main() {
    InitializeCriticalSection(&g_frameLock);
    g.runDir = std::filesystem::current_path() / ".workbuddy" / "capture-restart" / "fixture";
    std::filesystem::create_directories(g.runDir);
    g.running = true;
    assert(startCapture("fake", 1920, 1080, "NV12", 60));
    waitFor(acquired, 3);
    assert(g.captureRunning && graphRunning);
    outcome = 2;
    const int previousWidth = g.imgWidth;
    g.manualCropSize = 640;
    assert(!startCapture("fake", 1920, 1080, "BAD", 60));
    assert(g.captureRunning && graphRunning && g.imgWidth == previousWidth);
    assert(!startCapture("", 1920, 1080, "NV12", 60));
    assert(g.captureRunning && graphRunning);
    holdAcquire = true;
    const auto heldDeadline = GetTickCount64() + 2000;
    while (!acquireHeld && GetTickCount64() < heldDeadline) Sleep(1);
    assert(acquireHeld);
    outcome = 1;
    assert(!startCapture("removed", 1920, 1080, "NV12", 60));
    assert(!g.captureRunning && !graphRunning && !(g_captureSourceGeneration.load() & 1u));
    assert(g_frame.empty() && g.frameFps == 0 && g_lastFrameTime == 0);
    const auto stoppedSequence = g_frameSeq;
    holdAcquire = false;
    const unsigned idle = sleeping + 2;
    waitFor(sleeping, idle);
    assert(g_frameSeq == stoppedSequence && g_lastFrameTime == 0);
    // UDP fallback owns frame statistics while the local graph is unavailable.
    EnterCriticalSection(&g_frameLock);
    g.frameFps = 47;
    g_frame = {1, 2, 3};
    const auto sequence = g_frameSeq;
    LeaveCriticalSection(&g_frameLock);
    Sleep(1100);
    assert(g.frameFps == 47 && g_frameSeq == sequence);
    outcome = 3;
    try { startCapture("fake", 1920, 1080, "NV12", 60); assert(false); }
    catch (const std::runtime_error&) {}
    assert(!g.captureRunning && !(g_captureSourceGeneration.load() & 1u) && g_frame.empty());
    outcome = 0;
    for (int i = 0; i < 5; ++i) assert(startCapture("fake", 1920, 1080, "NV12", 60));
    const unsigned next = acquired + 3;
    waitFor(acquired, next);
    testUdpTransitions();
    Sleep(100);
    { std::lock_guard<std::mutex> lock(testMutex); assert(statisticsThreads.size() == 1); }
    std::puts("PASS graph restart/exception, single statistics thread, loopback UDP source transitions, fragment isolation and JPEG width on frame 100");
    return 0;
}
