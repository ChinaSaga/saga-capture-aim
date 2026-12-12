#include "cat_net_core.h"

#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")

#include <iostream>
#include <thread>
#include <charconv>
#include <chrono>

CatNetCore::CatNetCore() : read_io_context(), send_io_context(), read_socket(read_io_context), send_socket(send_io_context) {
}

CatNetCore::~CatNetCore() { closeMonitor(); }

CatNetCore::ErrorCode CatNetCore::init(const std::string& box_ip, int box_port, const std::string& uuid,
                                      int milliseconds, cat::Protocol protocol) {
    try {
        closeMonitor();
        asio::error_code ignored;
        send_socket.close(ignored);
        is_init = false;
        protocol_ = protocol;
        const auto parsed = std::from_chars(uuid.data(), uuid.data() + uuid.size(), uuid_, 16);
        if (uuid.size() != 8 || parsed.ec != std::errc{} || parsed.ptr != uuid.data() + uuid.size() ||
            box_port <= 0 || box_port > 65535) return INIT_FAILED;
        sequence_ = injectedButtons_ = 0;
        injectedKeys_ = {};
        if (protocol_ == cat::Protocol::Cat12) m_key = expandTo16Bytes(uuid);
        box_endpoint = asio::ip::udp::endpoint(asio::ip::make_address(box_ip), box_port);
        send_socket.open(asio::ip::udp::v4());
        send_socket.bind(asio::ip::udp::endpoint(asio::ip::udp::v4(), 0));
        
        CmdData cmd_data{
                .cmd = CMD_CONNECT
        };
        ErrorCode err = sendCmd(cmd_data, milliseconds);
        if (err != SUCCESS) {
            return err;
        }

        is_init = true;
        return SUCCESS;
    }
    catch (const std::exception&) {
        return SOCKET_FAILED;
    }
}

CatNetCore::ErrorCode CatNetCore::monitor(int server_port, int milliseconds) {
    if (!is_init) {
        return INIT_FAILED;
    }
    if (is_monitor) {
        return MONITOR_OPEN;
    }
    try {
        server_endpoint = asio::ip::udp::endpoint(asio::ip::udp::v4(), server_port);
        read_socket.open(asio::ip::udp::v4());
        read_socket.bind(server_endpoint);
        
        CmdData cmd_data{
                .cmd = CMD_MONITOR,
                .options = read_socket.local_endpoint().port()
        };
        is_monitor = true;
        startReceive();
        read_io_context_thread = std::thread([this]() {
            read_io_context.run();
        });

        ErrorCode err = sendCmd(cmd_data, milliseconds);
        if (err != SUCCESS) {
            closeMonitor();
            return err;
        }

        return SUCCESS;
    }
    catch (const std::exception&) {
        closeMonitor();
        return SOCKET_FAILED;
    }
}

void CatNetCore::closeMonitor() {
    const bool active = is_monitor.exchange(false);
    if (active && protocol_ == cat::Protocol::Km20 && is_init)
        sendCmd({.cmd = CMD_MONITOR}, 30); // Stop sending reports to the retired local port.
    read_io_context.stop();
    if (read_io_context_thread.joinable()) read_io_context_thread.join();
    asio::error_code ignored;
    read_socket.close(ignored);
    // Drain cancelled handlers before any new monitor session starts.
    read_io_context.restart();
    read_io_context.poll();
    read_io_context.restart();
    std::lock_guard<std::mutex> state(state_mutex);
    mouse_state = {};
    keyboard_state = {};
    lock_state = 0;
}

void CatNetCore::hidHandle(std::size_t receive_len) {
    if (protocol_ == cat::Protocol::Km20) {
        kmReport(receive_len);
        return;
    }
    if (receive_len < AES_BLOCK_SIZE) {
        return;
    }
    const auto* encrypt_buf = reinterpret_cast<const unsigned char*>(buffer.data());
    unsigned char buf[1024];
    int len = aes128CBCDecrypt(encrypt_buf, static_cast<int>(receive_len), m_key.data(), buf);
    
    HidData hid_data{};
    if (len >= static_cast<int>(sizeof(HidData))) {
        std::memcpy(&hid_data, buf, sizeof(HidData));
    }
    else {
        return;
    }

    std::unique_lock state(state_mutex);
    const auto& mouse = hid_data.mouse_data;
    const auto& keyboard = hid_data.keyboard_data;
    const bool changed = (mouse.code >= 0x110 && mouse.code <= 0x114 &&
        mouse_state.isKeyPressed(mouse.code) != (mouse.value != 0)) ||
        (keyboard.code > 0 && keyboard.code < 128 &&
        keyboard_state.isKeyPressed(keyboard.code) != (keyboard.value != 0));
    mouse_state.updateKeyState(hid_data.mouse_data.code, hid_data.mouse_data.value);
    mouse_state.updateAxis(hid_data.mouse_data.mouseEvent.x, hid_data.mouse_data.mouseEvent.y, hid_data.mouse_data.mouseEvent.wheel);

    keyboard_state.updateKeyState(hid_data.keyboard_data.code, hid_data.keyboard_data.value);
    lock_state = hid_data.keyboard_data.lock;
    if (changed) {
        input_revision.fetch_add(1, std::memory_order_release);
        state.unlock();
        input_changed.notify_all();
    }
}

void CatNetCore::kmReport(std::size_t length) {
    if (length != sizeof(cat::km::Report)) return;
    cat::km::Report report;
    std::memcpy(&report, buffer.data(), sizeof(report));
    KeyStateManager keys;
    for (unsigned i = 0; i < 8; ++i)
        if (report.modifiers & (1u << i)) keys.updateKeyState(cat::km::linuxCode[224+i], true);
    for (const auto key : report.keys) {
        const auto code = cat::km::linuxCode[key];
        if (code) keys.updateKeyState(code, true);
    }
    std::unique_lock state(state_mutex);
    bool changed = keys.keyStateBitset != keyboard_state.keyStateBitset;
    keyboard_state = keys;
    for (uint16_t i = 0; i < 5; ++i) {
        const bool pressed = (report.buttons & (1u << i)) != 0;
        changed |= mouse_state.isKeyPressed(0x110 + i) != pressed;
        mouse_state.updateKeyState(0x110 + i, pressed);
    }
    mouse_state.updateAxis(report.x, report.y, report.wheel);
    if (changed) {
        input_revision.fetch_add(1, std::memory_order_release);
        state.unlock();
        input_changed.notify_all();
    }
}

void CatNetCore::waitForInputChange(uint64_t revision, int timeoutMs) {
    std::unique_lock state(state_mutex);
    input_changed.wait_for(state, std::chrono::milliseconds(timeoutMs),
        [&] { return inputRevision() != revision || !is_monitor.load(); });
}

void CatNetCore::wakeInputWaiters() {
    {
        std::lock_guard state(state_mutex);
        input_revision.fetch_add(1, std::memory_order_release);
    }
    input_changed.notify_all();
}

void CatNetCore::startReceive() {
    read_socket.async_receive_from(
        asio::buffer(buffer), monitor_sender,
        [this](asio::error_code ec, std::size_t len) {
            if (!ec && len > 0 && monitor_sender.address() == box_endpoint.address()) {
                hidHandle(len);
            }
            if ((!ec || ec == asio::error::message_size) && is_monitor.load()) startReceive();
            else if (ec) is_monitor = false;
        });
}

CatNetCore::ErrorCode CatNetCore::receiveAck(CmdData data, int milliseconds) {
    std::array<char, 1024> buf{};
    const auto sock_fd = send_socket.native_handle();

    timeval timeout{};
    timeval* timeout_ptr = nullptr;

    if (milliseconds != -1) {
        timeout.tv_sec = milliseconds / 1000;
        timeout.tv_usec = (milliseconds % 1000) * 1000;
        timeout_ptr = &timeout;
    }

    fd_set read_fds;
    FD_ZERO(&read_fds);
    FD_SET(sock_fd, &read_fds);
    int result = select(0, &read_fds, nullptr, nullptr, timeout_ptr);
    if (result > 0) {
        asio::ip::udp::endpoint sender;
        size_t len = send_socket.receive_from(asio::buffer(buf), sender);
        if (sender != box_endpoint) return RECEIVE_FAILED;
        if (len > 0) {
            const auto* encrypt_buf = reinterpret_cast<const unsigned char*>(buf.data());
            unsigned char decrypt_buf[1024];
            CmdData cmdData{};
            int decrypt_len = aes128CBCDecrypt(encrypt_buf, static_cast<int>(len), m_key.data(), decrypt_buf);
            if (decrypt_len >= sizeof(CmdData)) {
                std::memcpy(&cmdData, decrypt_buf, sizeof(CmdData));
                if (cmdData.cmd == data.cmd) {
                    return SUCCESS;
                }
            }
            return RECEIVE_FAILED;
        }
    }
    else if (result == 0) {
        return RECEIVE_TIMEOUT;
    }
    return RECEIVE_FAILED;
}

CatNetCore::ErrorCode CatNetCore::sendKm(CmdData data, int milliseconds) {
    namespace km = cat::km;
    using Clock = std::chrono::steady_clock;
    km::Header header{uuid_, static_cast<uint32_t>(Clock::now().time_since_epoch().count()), sequence_++, 0};
    km::Mouse mouse{injectedButtons_};
    auto keys = injectedKeys_;
    const void* body = nullptr;
    size_t bytes = 0;
    switch (data.cmd) {
    case CMD_CONNECT:
        header.command = km::connect;
        break;
    case CMD_MONITOR:
        header.command = km::monitor;
        header.argument = data.options ? 0xaa550000u | data.options : 0;
        break;
    case CMD_MOUSE_BUTTON: {
        if (data.options < 0x110 || data.options > 0x114) return SEND_FAILED;
        const unsigned index = data.options - 0x110;
        header.command = km::buttonCommand[index];
        if (data.value1) mouse.buttons |= 1u << index;
        else mouse.buttons &= ~(1u << index);
        body = &mouse;
        bytes = sizeof(mouse);
        break;
    }
    case CMD_MOUSE_MOVE:
    case CMD_MOUSE_AUTO_MOVE:
        header.command = data.cmd == CMD_MOUSE_MOVE ? km::move : km::autoMove;
        if (data.cmd == CMD_MOUSE_AUTO_MOVE) header.argument = data.options;
        mouse.x = data.value1;
        mouse.y = data.value2;
        body = &mouse;
        bytes = sizeof(mouse);
        break;
    case CMD_KEYBOARD_BUTTON:
        if (!km::update(keys, data.options, data.value1 != 0)) return SEND_FAILED;
        header.command = km::keyboard;
        body = &keys;
        bytes = sizeof(keys);
        break;
    default:
        return SEND_FAILED;
    }
    std::array<unsigned char, sizeof(header) + sizeof(mouse)> packet;
    std::memcpy(packet.data(), &header, sizeof(header));
    if (bytes) std::memcpy(packet.data()+sizeof(header), body, bytes);
    asio::error_code ec;
    const auto sent = send_socket.send_to(asio::buffer(packet.data(), sizeof(header)+bytes), box_endpoint, 0, ec);
    if (ec || sent != sizeof(header)+bytes) return SEND_FAILED;
    // A lost ACK does not mean the device ignored a press. Remember the intended
    // state for subsequent releases. Motion is relative and never retransmitted.
    injectedButtons_ = mouse.buttons;
    injectedKeys_ = keys;
    const auto deadline = Clock::now() + std::chrono::milliseconds(milliseconds);
    for (;;) {
        timeval timeout{};
        if (milliseconds >= 0) {
            const auto us = std::chrono::ceil<std::chrono::microseconds>(deadline - Clock::now()).count();
            if (us <= 0) return RECEIVE_TIMEOUT;
            timeout.tv_sec = static_cast<long>(us / 1000000);
            timeout.tv_usec = static_cast<long>(us % 1000000);
        }
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(send_socket.native_handle(), &fds);
        const int ready = select(0, &fds, nullptr, nullptr, milliseconds < 0 ? nullptr : &timeout);
        if (!ready) return RECEIVE_TIMEOUT;
        if (ready < 0) return RECEIVE_FAILED;
        asio::ip::udp::endpoint sender;
        const auto len = send_socket.receive_from(asio::buffer(packet), sender, 0, ec);
        if (ec == asio::error::message_size) continue;
        if (ec) return RECEIVE_FAILED;
        // CAT firmware echoes either the header or the complete datagram.
        if (sender == box_endpoint && (len == sizeof(header) || len == sent) &&
            std::memcmp(packet.data(), &header, sizeof(header)) == 0) return SUCCESS;
    }
}

CatNetCore::ErrorCode CatNetCore::sendCmd(CmdData data, int milliseconds) {
    std::lock_guard lock(command_mutex);
    if (!send_socket.is_open()) {
        return SOCKET_FAILED;
    }
    if (protocol_ == cat::Protocol::Km20) return sendKm(data, milliseconds);
    unsigned char iv[AES_BLOCK_SIZE];
    if (BCryptGenRandom(nullptr, iv, sizeof(iv), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return ENCRYPTION_FAILED;
    unsigned char cmd_buf[sizeof(CmdData)];
    memcpy(cmd_buf, &data, sizeof(CmdData));

    unsigned char encrypt_buf[1024];
    int encrypt_len = aes128CBCEncrypt(cmd_buf, sizeof(CmdData), m_key.data(), iv, encrypt_buf);

    if (encrypt_len <= 0) {
        return ENCRYPTION_FAILED;
    }

    try {
        for (unsigned drained = 0; drained < 64; ++drained) {
            fd_set read_fds;
            FD_ZERO(&read_fds);
            FD_SET(send_socket.native_handle(), &read_fds);
            timeval timeout = { 0, 0 };
            int result = select(0, &read_fds, nullptr, nullptr, &timeout);
            if (result > 0) {
                std::array<char, 1024> recv_buf{};
                asio::error_code ec;
                asio::ip::udp::endpoint sender;
                send_socket.receive_from(asio::buffer(recv_buf), sender, 0, ec);
                if (ec) return RECEIVE_FAILED;
            }
            else if (result == 0) {
                break;
            }
            else return RECEIVE_FAILED;
        }

        std::size_t size = send_socket.send_to(asio::buffer(encrypt_buf, encrypt_len), box_endpoint);
        if (size <= 0) {
            return SEND_FAILED;
        }
        return receiveAck(data, milliseconds);
    }
    catch (asio::system_error&) {
        return SEND_FAILED;
    }
}

CatNetCore::ErrorCode CatNetCore::mouseMove(int16_t x, int16_t y) {
    if (!is_init) {
        return INIT_FAILED;
    }
    CmdData cmd_data{
            .cmd = CMD_MOUSE_MOVE
    };
    cmd_data.value1 = x;
    cmd_data.value2 = y;
    return sendCmd(cmd_data);
}

CatNetCore::ErrorCode CatNetCore::mouseMoveAuto(int16_t x, int16_t y, int16_t ms) {
    if (!is_init) {
        return INIT_FAILED;
    }
    CmdData cmd_data{
            .cmd = CMD_MOUSE_AUTO_MOVE
    };
    cmd_data.options = ms;
    cmd_data.value1 = x;
    cmd_data.value2 = y;
    return sendCmd(cmd_data, ms + 300);
}

CatNetCore::ErrorCode CatNetCore::mouseButton(uint16_t code, uint16_t value) {
    if (!is_init) {
        return INIT_FAILED;
    }
    CmdData cmd_data{
            .cmd = CMD_MOUSE_BUTTON
    };
    cmd_data.options = code;
    cmd_data.value1 = static_cast<int16_t>(value);
    return sendCmd(cmd_data);
}

CatNetCore::ErrorCode CatNetCore::tapMouseButton(uint16_t code, int16_t ms) {
    if (!is_init) {
        return INIT_FAILED;
    }
    CmdData cmd_data{
            .cmd = CMD_MOUSE_BUTTON
    };
    cmd_data.options = code;
    cmd_data.value1 = 1;
    sendCmd(cmd_data);
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    cmd_data.value1 = 0;
    return sendCmd(cmd_data);
}

CatNetCore::ErrorCode CatNetCore::keyboardButton(uint16_t code, uint16_t value) {
    if (!is_init) {
        return INIT_FAILED;
    }
    CmdData cmd_data{
            .cmd = CMD_KEYBOARD_BUTTON
    };
    cmd_data.options = code;
    cmd_data.value1 = static_cast<int16_t>(value);
    return sendCmd(cmd_data);
}

CatNetCore::ErrorCode CatNetCore::tapKeyboardButton(uint16_t code, int16_t ms) {
    if (!is_init) {
        return INIT_FAILED;
    }
    CmdData cmd_data{
            .cmd = CMD_KEYBOARD_BUTTON
    };
    cmd_data.options = code;
    cmd_data.value1 = 1;
    sendCmd(cmd_data);
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    cmd_data.value1 = 0;
    return sendCmd(cmd_data);
}

bool CatNetCore::isMousePressed(uint16_t code) {
    std::lock_guard<std::mutex> state(state_mutex);
    if (!is_monitor) {
        return false;
    }
    return mouse_state.isKeyPressed(code);
}

bool CatNetCore::isKeyboardPressed(uint16_t code) {
    std::lock_guard<std::mutex> state(state_mutex);
    if (!is_monitor) {
        return false;
    }
    return keyboard_state.isKeyPressed(code);
}

bool CatNetCore::isLockKeyPressed(uint16_t code) {
    std::lock_guard<std::mutex> state(state_mutex);
    if (!is_monitor) {
        return false;
    }
    return (lock_state & code) != 0;
}

CatNetCore::ErrorCode CatNetCore::blockedMouse(uint16_t code, uint16_t value) {
    if (!is_init) {
        return INIT_FAILED;
    }
    CmdData cmd_data{
            .cmd = CMD_BLOCKED
    };
    cmd_data.options = 0x01;
    cmd_data.value1 = static_cast<int16_t>(code);
    cmd_data.value2 = static_cast<int16_t>(value);
    return sendCmd(cmd_data);
}

CatNetCore::ErrorCode CatNetCore::blockedKeyboard(uint16_t code, uint16_t value) {
    if (!is_init) {
        return INIT_FAILED;
    }
    CmdData cmd_data{
            .cmd = CMD_BLOCKED
    };
    cmd_data.options = 0x02;
    cmd_data.value1 = static_cast<int16_t>(code);
    cmd_data.value2 = static_cast<int16_t>(value);
    return sendCmd(cmd_data);
}

CatNetCore::ErrorCode CatNetCore::unblockedMouseAll() {
    if (!is_init) {
        return INIT_FAILED;
    }
    CmdData cmd_data{
            .cmd = CMD_UNBLOCKED_MOUSE_ALL
    };
    return sendCmd(cmd_data);
}

CatNetCore::ErrorCode CatNetCore::unblockedKeyboardAll() {
    if (!is_init) {
        return INIT_FAILED;
    }
    CmdData cmd_data{
            .cmd = CMD_UNBLOCKED_KEYBOARD_ALL
    };
    return sendCmd(cmd_data);
}
