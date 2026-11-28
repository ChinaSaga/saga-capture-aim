// Synthetic production BufferCB timing. Opens no devices and initializes no inference.
#include "../src/OpnecvCapture.cpp"
#include <chrono>
#include <vector>

int main() {
    SetThreadAffinityMask(GetCurrentThread(), 1);
    std::printf("AVX512=%d\n", capture_pixels::detail::wide_vectors_available());
    for (DWORD format : {MAKEFOURCC('N','V','1','2'), MAKEFOURCC('Y','U','Y','2'), MAKEFOURCC('P','0','1','0'), DWORD(BI_RGB)}) {
        const bool rgb = format == BI_RGB;
        const bool planar = !rgb && format != MAKEFOURCC('Y','U','Y','2');
        const int bpp = rgb ? 3 : format == MAKEFOURCC('N','V','1','2') ? 1 : 2;
        VIDEOINFOHEADER info{};
        auto& bi = info.bmiHeader;
        bi.biSize = sizeof(bi); bi.biWidth = 1920; bi.biHeight = -1080;
        bi.biPlanes = 1; bi.biBitCount = rgb ? 24 : bpp == 1 ? 12 : 16;
        bi.biCompression = format;
        bi.biSizeImage = 1920 * bpp * (planar ? 1620 : 1080);
        AM_MEDIA_TYPE type{};
        type.majortype = MEDIATYPE_Video; type.formattype = FORMAT_VideoInfo;
        type.pbFormat = reinterpret_cast<BYTE*>(&info); type.cbFormat = sizeof(info);
        type.subtype = rgb ? MEDIASUBTYPE_RGB24 : MEDIATYPE_Video;
        if (!rgb) type.subtype.Data1 = format;
        std::vector<BYTE> input(bi.biSizeImage);
        for (size_t i = 0; i < input.size(); ++i) input[i] = static_cast<BYTE>(i * 71 + i / 97);
        for (int width : {160, 320, 640, 161, 1920}) {
            FrameReceiver receiver;
            const int height = (std::min)(width, 640);
            if (!receiver.configure(type,1920,1080,height) || receiver.setRegion(width,height) != width) return 1;
            for (int i = 0; i < 100; ++i) receiver.BufferCB(0,input.data(),static_cast<long>(input.size()));
            std::vector<double> samples;
            for (int trial = 0; trial < 9; ++trial) {
                const auto begin = std::chrono::steady_clock::now();
                for (int i = 0; i < 400; ++i) receiver.BufferCB(0,input.data(),static_cast<long>(input.size()));
                samples.push_back(std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-begin).count()/400);
            }
            std::sort(samples.begin(),samples.end());
            CaptureFrame frame; unsigned long long seq = 0;
            if (!captureAcquire(frame,seq,0)) return 2;
            std::printf("format=%08lx width=%d height=%d median_us=%.3f p_min_us=%.3f checksum=%u\n",format,width,height,samples[4],samples[0],frame.bmp[54+73]);
            frame = {}; receiver.clear();
        }
    }
}
