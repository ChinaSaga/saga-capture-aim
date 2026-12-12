// Local KM protocol fixture. Nothing is sent to physical devices.
#define _WIN32_WINNT 0x0601
#include "../src/Makcu/cat/src/aes_functions.cpp"
#include "../src/Makcu/cat/src/cat_net_core.cpp"
#include "../src/Makcu/cat/src/catdevice.cpp"
#include <cassert>
#include <cstdio>
#pragma comment(lib,"ws2_32.lib")

using Udp = asio::ip::udp;
using EC = cat::ErrorCode;
using Button = cat::MouseButton;
using Bytes = std::array<uint8_t, 128>;
static uint32_t word(const Bytes& packet, size_t pos) {
    uint32_t value;
    std::memcpy(&value,packet.data()+pos,4);
    return value;
}
int main() {
    asio::io_context io;
    const auto local = asio::ip::address_v4::loopback();
    Udp::socket peer(io, {local,0});
    const auto port = peer.local_endpoint().port();
    cat::Device device;
    uint32_t index = 0;
    auto exchange = [&](auto fn, uint32_t cmd, size_t expected, bool drop = false) {
        EC result = EC::INIT_FAILED;
        std::thread send([&] { result = fn(); });
        Bytes bytes{};
        Udp::endpoint client;
        fd_set ready;
        FD_ZERO(&ready); FD_SET(peer.native_handle(), &ready);
        timeval timeout{1,0};
        assert(select(0,&ready,nullptr,nullptr,&timeout) == 1);
        const size_t n = peer.receive_from(asio::buffer(bytes),client);
        assert(n == expected && word(bytes,0) == 0x1234abcd && word(bytes,8) == index++ && word(bytes,12) == cmd);
        // Wrong UUID, sequence, command and truncated replies must not count.
        for (int offset : {0,8,12}) {
            bytes[offset] ^= 1;
            peer.send_to(asio::buffer(bytes.data(),16),client);
            bytes[offset] ^= 1;
        }
        peer.send_to(asio::buffer(bytes.data(),15),client);
        if (!drop) peer.send_to(asio::buffer(bytes.data(),(index&1) ? n : 16),client);
        send.join();
        assert(result == (drop ? EC::RECEIVE_TIMEOUT : EC::SUCCESS));
        return bytes;
    };
    assert(device.connect("127.0.0.1",port,"xyz",100) != EC::SUCCESS);
    exchange([&]{return device.connect("127.0.0.1",port,"1234ABCD",300);},0xaf3c2828,16);
    const auto request = exchange([&]{return device.startMonitor(0,300);},0x27388020,16);
    assert((word(request,4) >> 16) == 0xaa55);
    const Udp::endpoint monitor(local, uint16_t(word(request,4)));
    assert(monitor.port() && device.isMonitoring());
    for (unsigned i=0; i<5; ++i) {
        const auto b = static_cast<Button>(0x110+i);
        const uint32_t cmd = i == 0 ? 0x9823ae8d : i == 2 ? 0x97a3ae8d : 0x238d8212;
        assert(word(exchange([&]{return device.mouseDown(b);},cmd,72),16) == 1u<<i);
        const auto move = exchange([&]{return device.mouseMove(-321,123);},0xaede7345,72);
        assert(word(move,16) == 1u<<i && int32_t(word(move,20)) == -321 && word(move,24) == 123);
        auto up = exchange([&]{return device.mouseUp(b);},cmd,72);
        assert(!word(up,16) && !word(up,20) && !word(up,24));
    }
    auto key = [&](int code,bool down) {
        return exchange([&]{return down ? device.keyDown(code) : device.keyUp(code);},0x123c2c2f,28);
    };
    assert(key(97,true)[16] == 16);
    auto a = key(30,true);
    assert(a[16] == 16 && a[18] == 4 && a[19] == 0);
    assert(key(30,true)[19] == 0);
    assert(key(57,true)[19] == 44);
    assert(key(30,false)[18] == 44 && !key(57,false)[18] && !key(97,false)[16]);
    for (size_t i=1; i<cat::km::usage.size(); ++i) {
        const auto usage = cat::km::usage[i];
        if (usage) assert(cat::km::linuxCode[usage] == i);
    }
    std::array<uint8_t,20> report{};
    report[1] = 0x1f;
    report[9] = 0x22;
    report[10] = 4;
    report[11] = 44;
    auto revision = device.inputRevision();
    peer.send_to(asio::buffer(report),monitor);
    device.waitForInputChange(revision,300);
    assert(device.inputRevision() == revision+1);
    for (unsigned i=0; i<5; ++i) assert(device.isMouseButtonPressed(static_cast<Button>(0x110+i)));
    assert(device.isKeyPressed(30) && device.isKeyPressed(57) && device.isKeyPressed(42) && device.isKeyPressed(54));
    ++revision;
    report[2] = 19;
    peer.send_to(asio::buffer(report),monitor);
    report.fill(0);
    peer.send_to(asio::buffer(report.data(),19),monitor);
    device.waitForInputChange(revision,25);
    assert(device.inputRevision() == revision && device.isKeyPressed(30));
    peer.send_to(asio::buffer(report),monitor);
    device.waitForInputChange(revision,300);
    assert(device.inputRevision() == revision+1 && !device.isKeyPressed(30) && !device.isMouseButtonPressed(Button::LEFT));
    exchange([&]{return device.mouseMove(1,0);},0xaede7345,72,true);
    assert(!peer.available());
    const auto stop = exchange([&]{device.stopMonitor();return EC::SUCCESS;},0x27388020,16);
    assert(word(stop,4) == 0 && !device.isMonitoring());
    std::puts("PASS KM 2.0 handshake, filtered ACKs, mouse, HID keyboard, snapshots, timeout, monitor shutdown");
}
