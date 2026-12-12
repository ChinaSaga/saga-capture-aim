// KM 2.0 controller regressions. Build with tools/build_performance.ps1 (/I src).
// Only the loopback peer runs. No device discovery, configuration or live input.
#include "BoxController.cpp"
#include "Makcu/cat/src/aes_functions.cpp"
#include "Makcu/cat/src/cat_net_core.cpp"
#include "Makcu/cat/src/catdevice.cpp"
#include <cstdio>
#include <stdexcept>
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "ws2_32.lib")

AppState g;
namespace runtime_log { void write(const char*, ...) {} }
namespace saga {
int makcuMove(int, int) { return 0; }
int makcuMouseDown(int) { return 0; }
int makcuMouseUp(int) { return 0; }
int makcuMouseButtonState(int) { return 0; }
int makcuIsConnected() { return 0; }
}
const char* makcuStartupStatus() { return "MAKCU stub"; }

namespace {
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

class KmPeer {
    using Udp = asio::ip::udp;
    asio::io_context io;
    Udp::socket socket{io, {asio::ip::address_v4::loopback(), 0}};
    const int port = socket.local_endpoint().port();
    std::atomic<bool> running{true};
    std::thread worker;

    void serve() {
        while (running) {
            Udp::endpoint source;
            std::array<unsigned char, 128> bytes{};
            asio::error_code ec;
            const auto count = socket.receive_from(asio::buffer(bytes), source, 0, ec);
            if (ec) { Sleep(1); continue; }
            if (count < 16 || !source.address().is_loopback()) continue;
            cat::km::Header header{};
            std::memcpy(&header, bytes.data(), sizeof(header));
            // The box has one report destination. A stop from any old
            // command socket can cancel a newer subscription.
            if (header.command == cat::km::monitor) monitorPort = header.argument & 0xffff;
            if (header.command == cat::km::keyboard && count == 28) {
                firstUsage = bytes[18];
                ++keyboardPackets;
            }
            socket.send_to(asio::buffer(bytes.data(), 16), source, 0, ec);
        }
    }

public:
    std::atomic<int> monitorPort{0}, keyboardPackets{0}, firstUsage{0};
    KmPeer() {
        socket.non_blocking(true);
        worker = std::thread([this] { serve(); });
    }
    ~KmPeer() { running = false; worker.join(); }

    std::shared_ptr<CatSession> connectSession() const {
        auto session = std::make_shared<CatSession>();
        check(session->device.connect("127.0.0.1", port, "1234abcd", 300,
            cat::Protocol::Km20) == cat::ErrorCode::SUCCESS, "KM handshake");
        check(session->device.startMonitor(0, 300) == cat::ErrorCode::SUCCESS, "KM monitor");
        return session;
    }
};

void testDelayedReader(KmPeer& peer) {
    switchRoute(peer.connectSession());
    auto reader = activeCat.load();
    check(reader && peer.monitorPort != 0, "initial KM route");
    // Same ordering as a settings refresh in catWorker. A reader may retain
    // the old shared_ptr until after the new monitor has been acknowledged.
    switchRoute(nullptr);
    switchRoute(peer.connectSession());
    const int subscribed = peer.monitorPort.load();
    check(activeCat.load() && subscribed != 0, "replacement KM route");
    reader.reset();
    check(peer.monitorPort == subscribed, "retired session stopped the new monitor");
    switchRoute(nullptr);
    check(peer.monitorPort == 0, "final route shutdown must still stop reports");
}

void testUnsupportedBinding(KmPeer& peer) {
    switchRoute(peer.connectSession());
    g.rangePressActive = true;
    g.rangePressKey = 1113; // In range for imported settings, no KM keyboard usage.
    keyboardTick(GetTickCount64(), 50, 75);
    keyboardTick(GetTickCount64(), 50, 75);
    check(peer.keyboardPackets == 0, "unmapped key must stay local");
    check(activeCat.load() && activeCat.load()->online, "unmapped key marked KM offline");
    check(!repeatHeld && pendingKeyboardReleases.none(), "unmapped key queued a release");

    g.rangePressKey = 1057;
    switchRoute(nullptr);
    switchRoute(peer.connectSession());
    check(activeCat.load() && activeCat.load()->online, "unmapped key prevented reconnect");
    keyboardTick(GetTickCount64(), 50, 75);
    check(peer.keyboardPackets == 1 && peer.firstUsage == 44, "valid key down after reconnect");
    g.rangePressActive = false;
    keyboardTick(GetTickCount64(), 50, 75);
    check(peer.keyboardPackets == 2 && peer.firstUsage == 0, "valid key release after reconnect");
    switchRoute(nullptr);
}
}

int main() {
    KmPeer peer;
    g.running = true;
    try {
        testDelayedReader(peer);
        testUnsupportedBinding(peer);
        g.running = false;
        std::puts("PASS KM route replacement, unsupported binding, reconnect and release");
        return 0;
    } catch (const std::exception& e) {
        g.running = false;
        switchRoute(nullptr);
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
