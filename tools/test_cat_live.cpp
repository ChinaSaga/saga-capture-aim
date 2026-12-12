// Explicit hardware test. Run with the path to CAT盒子.ini and --move.
// Only relative movements are sent. No click, key press or saved input log.
#define _WIN32_WINNT 0x0601
#include "../src/Makcu/cat/src/aes_functions.cpp"
#include "../src/Makcu/cat/src/cat_net_core.cpp"
#include "../src/Makcu/cat/src/catdevice.cpp"
#include <filesystem>
#include <map>
#include <cstdio>
#pragma comment(lib,"ws2_32.lib")
#pragma comment(lib,"user32.lib")

struct Delta { long x = 0, y = 0; };
static std::map<HANDLE,Delta> deltas;
static LRESULT CALLBACK onMessage(HWND w, UINT m, WPARAM a, LPARAM b) {
    if (m == WM_INPUT) {
        RAWINPUT event{};
        UINT bytes = sizeof(event);
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(b), RID_INPUT, &event, &bytes,
            sizeof(RAWINPUTHEADER)) != UINT(-1) && event.header.dwType == RIM_TYPEMOUSE &&
            !(event.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
            auto& delta = deltas[event.header.hDevice];
            delta.x += event.data.mouse.lLastX;
            delta.y += event.data.mouse.lLastY;
        }
    }
    return DefWindowProcW(w,m,a,b);
}
static void drain() {
    const auto start = GetTickCount64();
    do {
        MSG m;
        while (PeekMessageW(&m,nullptr,0,0,PM_REMOVE)) DispatchMessageW(&m);
        Sleep(1);
    } while (GetTickCount64() - start < 120);
}
int wmain(int argc, wchar_t** argv) {
    if (argc != 3 || std::wstring_view(argv[2]) != L"--move") return 2;
    const auto ini = std::filesystem::absolute(argv[1]);
    auto read = [&](const wchar_t* key) {
        wchar_t value[128]{};
        GetPrivateProfileStringW(L"CAT",key,L"",value,128,ini.c_str());
        std::string ascii;
        for (auto* p = value; *p; ++p) {
            if (*p > 127) return std::string{};
            ascii.push_back(static_cast<char>(*p));
        }
        return ascii;
    };
    const auto protocol = read(L"Protocol") == "1.2" ? cat::Protocol::Cat12 : cat::Protocol::Km20;
    cat::Device device;
    auto status = device.connect(read(L"IP"), std::atoi(read(L"Port").c_str()), read(L"UUID"), 300, protocol);
    if (status == cat::ErrorCode::SUCCESS) status = device.startMonitor(0,300);
    std::printf("protocol=%s connect+monitor=%d\n", protocol == cat::Protocol::Km20 ? "2.0" : "1.2", int(status));
    if (status != cat::ErrorCode::SUCCESS) return 3;
    WNDCLASSW wc{};
    wc.lpfnWndProc = onMessage;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"CatMotionProbe";
    RegisterClassW(&wc);
    auto w = CreateWindowW(wc.lpszClassName,L"",0,0,0,0,0,HWND_MESSAGE,nullptr,wc.hInstance,nullptr);
    RAWINPUTDEVICE mouse{1,2,RIDEV_INPUTSINK,w};
    if (!w || !RegisterRawInputDevices(&mouse,1,sizeof(mouse))) return 4;
    std::vector<double> times;
    for (int i = 0; i < 1000; ++i) {
        const auto begin = std::chrono::steady_clock::now();
        if (device.mouseMove(0,0) != cat::ErrorCode::SUCCESS) return 5;
        times.push_back(std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-begin).count());
    }
    std::sort(times.begin(),times.end());
    std::printf("zero_move_acks=1000 p50_ms=%.4f p95_ms=%.4f p99_ms=%.4f\n",times[500],times[949],times[989]);
    drain();
    HANDLE target = nullptr;
    int matched = 0;
    for (Delta move : {Delta{13,0},Delta{-13,0},Delta{0,9},Delta{0,-9}}) {
        deltas.clear();
        POINT before{},after{};
        GetCursorPos(&before);
        status = device.mouseMove(short(move.x),short(move.y));
        drain();
        GetCursorPos(&after);
        bool found = false;
        for (const auto& [handle,delta] : deltas) {
            if (handle && (!target || handle == target) && delta.x == move.x && delta.y == move.y) {
                found = true;
                target = handle;
            }
        }
        std::printf("sent=(%ld,%ld) ack=%d raw_match=%d cursor_delta=(%ld,%ld)\n",
            move.x,move.y,int(status),found,after.x-before.x,after.y-before.y);
        if (status != cat::ErrorCode::SUCCESS) return 6;
        if (found) ++matched;
    }
    DestroyWindow(w);
    return matched == 4 ? 0 : 7; // ACK only, output may be connected to a second PC.
}
