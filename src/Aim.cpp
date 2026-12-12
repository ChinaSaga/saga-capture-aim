#include "Inference.h"
#include "App.h"
#include "AimLock.h"
#include "CoefficientMove.h"
#include "SpeedCompensation.h"
#include "FrameWait.h"
#include "RuntimeLog.h"
#include "ModelFiles.h"
#include "AdaptiveCapture.h"
#include "WideSearch.h"
#include "ConfidenceCalibration.h"
#include "EncodedImage.h"
#include <opencv2/imgcodecs.hpp>

#include <cstdarg>

// ============================================================================
//  接口_相对矩形中心的最大归一化比例
//  小于 1 说明在框内，大于 1 说明在框外
// ============================================================================
double normRatioRel(int px, int py, int x1, int y1, int x2, int y2)
{
    double cx = ((double)x1 + (double)x2) * 0.5;
    double cy = ((double)y1 + (double)y2) * 0.5;
    double hw = std::fabs((double)x2 - (double)x1) * 0.5;
    double hh = std::fabs((double)y2 - (double)y1) * 0.5;
    if (hw < 1e-6) hw = 1e-6;
    if (hh < 1e-6) hh = 1e-6;

    double dx = std::fabs((double)px - cx) / hw;
    double dy = std::fabs((double)py - cy) / hh;

    return (dx > dy) ? round2(dx) : round2(dy);
}

// ============================================================================
//  接口_鼠标移动
// ============================================================================
static RunTimer g_delayTimer;     // 集_延时时间
static RunTimer g_durTimer;       // 集_持续时间

namespace {

// Both the inference producer and the movement consumer reset this state under g_moveLock.
coefficient_move::CommandAccumulator counts;
std::uint64_t moveTargetRevision = 0; // Protected by g_moveLock, unlike the per-frame cancellation token.

void resetMoveCounts() {
    counts = {};
    ++moveTargetRevision;
    ++g.moveGeneration;
}

void clearPendingMove() {
    EnterCriticalSection(&g_moveLock);
    g.moveDx = g.moveDy = 0;
    resetMoveCounts();
    LeaveCriticalSection(&g_moveLock);
}

void publishMove(coefficient_move::Point move, double gain, std::uint64_t token,
                 std::uint64_t epoch, long long frameTime, bool sameTarget) {
    EnterCriticalSection(&g_moveLock);
    // The active model or profile may have changed during postprocessing.
    // Do not overwrite an already published observation of the new session.
    if (g.inferPaused || epoch != g.inferenceEpoch || token != g.aimProfiles.token()) {
        LeaveCriticalSection(&g_moveLock);
        return;
    }
    if (!sameTarget || g.moveProfileToken != token || g.moveEpoch != epoch ||
        frameTime - g.moveFrameTime >= 125) {
        resetMoveCounts();
    } else {
        // A newer observation supersedes unsent segments, even for the same
        // target. Keep fractional counts across observations of that target.
        ++g.moveGeneration;
    }
    g.moveDx = move.x;
    g.moveDy = move.y;
    g.moveGain = gain;
    g.moveProfileToken = token;
    g.moveEpoch = epoch;
    g.moveFrameTime = frameTime;
    LeaveCriticalSection(&g_moveLock);
    g.moveWake.notify();
}

bool trackingDelayed(const RuntimeSettings& settings) {
    if (!settings.delayFreq) return false;
    if (g.delayStarted) {
        if (g_delayTimer.ms() < settings.delayFreq) return true;
        g.delayStarted = false;
        g.aimStarted = true;
    }
    if (g.aimStarted) {
        g_durTimer.start();
        g.aimStarted = false;
        g.delayStarted = false;
    } else if (g_durTimer.ms() >= settings.lockFreq) {
        g.delayStarted = true;
        g_delayTimer.start();
    }
    return false;
}

// Only the movement worker consumes observations and updates the interval timers.
void consumeMovement(const RuntimeSettings& settings)
{
    // Consume before device I/O: a new frame published during the trajectory
    // belongs to the next call and must never be erased after this move.
    EnterCriticalSection(&g_moveLock);
    const auto now = nowMs();
    const bool valid = g.aimKeyDown && !g.inferPaused &&
        g.moveProfileToken == g.aimProfiles.token() && g.moveEpoch == g.inferenceEpoch &&
        now - g_lastFrameTime < 125 && now - g.moveFrameTime < 125;
    if (!valid) {
        resetMoveCounts();
        g.moveDx = g.moveDy = 0;
    }
    if (trackingDelayed(settings) || (g.moveDx == 0 && g.moveDy == 0)) {
        LeaveCriticalSection(&g_moveLock);
        return;
    }
    const coefficient_move::Point desired{g.moveDx, g.moveDy};
    const double gain = g.moveGain;
    const auto generation = g.moveGeneration.load();
    const auto targetRevision = moveTargetRevision;
    const auto command = counts.quantize(desired);
    g.moveDx = g.moveDy = 0;
    LeaveCriticalSection(&g_moveLock);
    if (command.x == 0 && command.y == 0) return;

    const POINT sent = moveWithSteps(static_cast<float>(command.x), static_cast<float>(command.y),
        settings.moveDelay, static_cast<float>(desired.x / gain),
        static_cast<float>(desired.y / gain), static_cast<float>(gain), generation);
    EnterCriticalSection(&g_moveLock);
    if (sent.x || sent.y) {
        g.moveDispatchedX += sent.x;
        g.moveDispatchedY += sent.y;
        ++g.moveDispatchSequence;
    } else if (targetRevision == moveTargetRevision && std::abs(command.x) <= 1 && std::abs(command.y) <= 1) {
        // Retry an unsent count with the next live observation. A long device
        // delay must never build a queue of moves from old frames.
        counts.remainder.x = std::clamp(counts.remainder.x + command.x, -1.0, 1.0);
        counts.remainder.y = std::clamp(counts.remainder.y + command.y, -1.0, 1.0);
    }
    LeaveCriticalSection(&g_moveLock);
}
} // namespace

// ============================================================================
//  线程_鼠标移动
// ============================================================================
void mouseMoveThread()
{
    optThread();                 // S_优化_Thread
    RuntimeSettingsStore::Reader settings(g.settings);
    while (g.running.load())
    {
        g.moveWake.arm();
        const auto& current = settings.get();
        consumeMovement(current);
        // A configured interval still needs its timer tick. Otherwise wait
        // until the next publication, settings update, shutdown or expiry.
        g.moveWake.wait(current.delayFreq ? 1 : 125);
    }
}

// ============================================================================
//  线程_扳机线程
// ============================================================================
void triggerThread()
{
    optThread();                 // S_优化_Thread
    long long lastShot = 0;
    RuntimeSettingsStore::Reader settings(g.settings);
    while (g.running.load())
    {
        if (g.triggerFire && g.triggerDown && !g.inferPaused &&
            g.triggerEpoch == g.inferenceEpoch && nowMs() - g_lastFrameTime < 125 &&
            nowMs() - g.resultFrameTime < 125)
        {
            long long t = nowMs();
            if (t - lastShot > settings.get().shotInterval)
            {
                makcuDown(1);
                sleepMs(randInt(88, 138));
                makcuUp(1);
                lastShot = t;
            }
        }
        sleepMs(1);
    }
}

// ============================================================================
//  线程_死循环推理（NCNN = 1 / ONNX = 2 / TensorRT = 3 共用）
// ============================================================================
// ============================================================================
//  暂停 / 恢复推理线程（切换「中心识别范围」时用）
//  暂停期间推理线程空转，并且清掉画框与移动意图 —— 否则旧裁剪尺寸算出来的
//  坐标会配着新的 全_图片宽高 用，中心和框都会错位。
// ============================================================================
static void clearVisualResult()
{
    EnterCriticalSection(&g_drawLock);
    g.canDraw = false;
    std::memset(g.boxes, 0, sizeof(g.boxes));
    LeaveCriticalSection(&g_drawLock);
    g.nearestDist = 0;
    g.triggerFire = false;
}

static void clearInferenceResult()
{
    clearVisualResult();
    clearPendingMove();
}
void inferPause(bool paused)
{
    g.inferPaused = paused;
    if (paused) {
        ++g.inferenceEpoch;
        clearInferenceResult();
    }
}

// ============================================================================
//  选靶：同人物聚类 + 锁定粘滞 —— 逻辑全部在 AimLock.h（纯函数，可单测）
//  这里只负责把 targets[] 喂进去、把选中结果落到 最近距离/十字线 上。
//  为什么需要它见 AimLock.h 顶部的说明（头被折叠就跳人 + 头身互相抢锁 = 疯狂摇晃）。
// ============================================================================
void aimThread(int engineWanted)
{
    optThread();                 // S_优化_Thread
    // 注意：不能声明成 static，两个推理线程共用同一个 aimThread，
    // 静态数组会被两线程共享导致数据竞争（易语言里是两个独立子程序）
    DetectObject objs[99];
    LockTarget   targets[99];
    aimlock::Box cand[99];
    DrawBox drawSnapshot[99];


    // 锁定记忆：上一帧锁定那个「人」的各部位框。必须是本线程的局部变量
    // （两个推理线程共用同一个 aimThread，写成 static 会互相打架）
    aimlock::Memory lockMem;
    speed_compensation::Controller motion;
    bool hasMovementTarget = false;
    coefficient_move::Point previousTotals;
    std::uint64_t lastProfileToken = 0;
    std::uint64_t lastInferenceEpoch = 0;

    RunTimer runTimer, inferTimer;
    runTimer.start();
    char profileSetting[16]{};
    const bool profileTrt = engineWanted == 3 &&
        GetEnvironmentVariableA("SAGA_TRT_PROFILE", profileSetting, sizeof(profileSetting)) &&
        !strcmp(profileSetting, "1");
    ULONGLONG profileTick = GetTickCount64();
    unsigned profileFrames = 0;
    double profileTotal = 0, profilePre = 0, profileSubmit = 0,
        profileWait = 0, profilePost = 0, profileGpu = 0;

    std::vector<unsigned char> localFrame;
    long long localSeq = -1;
    unsigned long long captureSequence = 0;
    CaptureFrame captureFrame;
    std::string loadedModel;
    bool modelAttempted = false;
    bool modelReady = false;
    bool modelGroup = false;
    std::vector<int> groupSizes;
    int activeSize = 0, requestedSize = 0, searchSize = 0;
    int activeWidth = 0;
    bool activeWide = false, activeDirect = false;
    adaptive_capture::Controller adaptiveRange;
    bool remoteSizeWarned = false;
    std::filesystem::path groupDirectory;
    auto selectVariant = [&](int size) {
        const auto base = groupDirectory / std::to_wstring(size);
        if (engineWanted == 1) return saga::ncnn_select_cached((base.wstring()+L".param").c_str(), (base.wstring()+L".bin").c_str(), 1, 0, size);
        if (engineWanted == 2) return saga::onnx_select_cached((base.wstring()+L".onnx").c_str(), (groupDirectory / L"空类别.txt").c_str(), true, size);
        return saga::trt_select_cached((base.wstring()+L".trt").c_str(), size);
    };
    auto destroyModels = [&] {
        if (engineWanted == 1) saga::ncnn_destroy();
        else if (engineWanted == 2) saga::onnx_destroy();
        else saga::trt_destroy();
    };
    auto modelError = [&] {
        return utf8ToAnsi(engineWanted == 1 ? saga::ncnn_last_error() : engineWanted == 2 ? saga::onnx_last_error() : saga::trt_last_error());
    };
    auto failModel = [&](const std::string& reason) {
        modelReady = false;
        {
            std::lock_guard<std::mutex> selection(g.modelMutex);
            if (g.engine != engineWanted || g.modelName != loadedModel) return;
            g.modelStatus = model_status::State::Failed;
            ++g.inferenceEpoch;
            g.inferFps = g.inferMs = 0; g.inferMsPrecise = 0; g.resultFrameTime = 0;
            clearInferenceResult();
        }
        runtime_log::write("[infer] 模型不可用：引擎=%d，模型=%s，原因=%s", engineWanted, loadedModel.c_str(), reason.c_str());
        // A retry always rechecks the files and recreates the engine. Cancel
        // leaves a visible failed state without a per-frame popup loop.
        if (uiModelError(model_status::failure(g.modelDirectory(), loadedModel, engineWanted, modelGroup, reason)))
            modelAttempted = false;
    };
    bool firstInference = true;
    RuntimeSettingsStore::Reader settingsReader(g.settings);
    float accuracy = settingsReader.get().conf;
    if (accuracy < 0.1f) accuracy = 0.1f;
    int   detectCount = 0;
    int   prevNearestRange = 0;        // 局_画框最近范围（上一帧距离）
    // 锁定点坐标跨帧保留，供画板和下一帧的范围比较使用。
    int   nearestX = 0, nearestY = 0;

    while (g.running.load())
    {
        if (g.engine != engineWanted) {

            // Keep only the selected engine's GPU allocations resident. Returning
            // to an engine also retries a model whose previous load failed.
            if (modelAttempted || modelReady || !loadedModel.empty()) {
                if (engineWanted == 1) saga::ncnn_destroy();
                else if (engineWanted == 2) saga::onnx_destroy();
                else saga::trt_destroy();
                loadedModel.clear();
                modelAttempted = false;
                modelReady = false;
            }
            std::unique_lock selection(g.modelMutex);
            g.engineChanged.wait(selection, [&] { return !g.running || g.engine == engineWanted; });
            continue;
        }
        if (g.inferPaused.load()) {  sleepMs(2); continue; }   // 切换识别范围中：等新画面
        const bool directCapture = g.captureRunning.load();
        long long inputFrameTime = 0;
        double observationTimeMs = 0;
        const auto& settings = settingsReader.get();
        auto inferenceEpoch = g.inferenceEpoch.load();
        const bool fullScreenSearch = g.fullScreenSearch.load();
        if (lastInferenceEpoch != inferenceEpoch) {
            lockMem = {};
            hasMovementTarget = false;
            motion.reset();
            requestedSize = searchSize;
            adaptiveRange.reset();
            prevNearestRange = nearestX = nearestY = 0;
            detectCount = 0; runTimer.start();
            lastInferenceEpoch = inferenceEpoch;
        }
        // ---------------- 模型加载 ----------------
        const std::string req = g.selectedModelName();
        if (g.engine != engineWanted) continue;
        if (!modelAttempted || loadedModel != req)
        {

            loadedModel = req;
            modelAttempted = true;
            try {
                runtime_log::write("[infer] 开始加载模型：引擎=%d，模型=%s", engineWanted, req.c_str());
                firstInference = true;
                clearInferenceResult();
                modelReady = false;
                destroyModels();
                modelGroup = model_files::isGroup(g.modelDirectory(), file_paths::wide(req));
                {
                    std::lock_guard<std::mutex> selection(g.modelMutex);
                    if (g.modelName != req || g.engine != engineWanted) continue;
                    g.adaptiveCapture = modelGroup;
                    g.modelStatus = model_status::State::Loading;
                    g.inferFps = g.inferMs = 0; g.inferMsPrecise = 0;
                }
                groupSizes.clear(); activeWidth = activeSize = requestedSize = searchSize = 0;
                adaptiveRange.reset();
                if (req.empty()) { failModel("未选择模型，请先在网页选择模型和对应引擎。"); continue; }
                if (modelGroup) {
                    groupDirectory = g.modelDirectory() / file_paths::wide(req);
                    const auto available = model_files::groupSizes(groupDirectory, engineWanted);
                    if (available.empty()) {
                        failModel("模型组没有当前引擎可用的尺寸文件；NCNN 需要同尺寸的 param 和 bin。");
                        continue;
                    }
                    // Load and warm each available size once; subsequent changes only select a cached instance.
                    for (int size : available) {
                        int rc = selectVariant(size);
                        if (rc == 0) {
                            std::vector<unsigned char> warm(size_t(size) * size * 3, 114);
                            const auto detect = engineWanted == 1 ? ncnnDetectBgr : engineWanted == 2 ? onnxDetectBgr : trtDetectBgr;
                            rc = detect(warm.data(), size, size, size_t(size)*3, accuracy, settings.nms, objs);
                        }
                        if (rc >= 0) groupSizes.push_back(size);
                        else runtime_log::write("[adaptive] 模型组=%s，尺寸=%d，加载或预热失败：%s", req.c_str(), size, modelError().c_str());
                        if (g.engine != engineWanted || g.selectedModelName() != req) break;
                    }
                    if (g.engine != engineWanted || g.selectedModelName() != req) continue;
                    searchSize = adaptive_capture::largestSize(groupSizes);
                    if (!searchSize) {
                        failModel("所有尺寸均加载或预热失败。" + modelError());
                        continue;
                    }
                    requestedSize = searchSize;
                    modelReady = true;
                }
                else {
                    if (engineWanted == 1)
                    {
                        const auto par = g.modelDirectory() / file_paths::wide(req + ".param");
                        const auto bin = g.modelDirectory() / file_paths::wide(req + ".bin");
                        if (fileExists(bin) && fileExists(par))
                        {
                            int rc = sagaNcnnCreate(par.c_str(), bin.c_str(), 1, 0);
                            if (rc != 0)
                            {
                                const auto detail = utf8ToAnsi(saga::ncnn_last_error());
                                runtime_log::write("[infer] NCNN 加载失败：%s", detail.c_str());
                                failModel("模型加载失败，错误码：" + std::to_string(rc) + "\n" + detail);
                                continue;
                            }
                            modelReady = true;
                        }
                        else
                        {
                            failModel("模型的 .param 或 .bin 文件不存在或无法访问。");
                            continue;
                        }
                    }
                    else if (engineWanted == 2)
                    {
                        const auto onnx = g.modelDirectory() / file_paths::wide(req + ".onnx");
                        if (fileExists(onnx))
                        {
                            // The model and labels share the dedicated model directory.
                            const auto txt = g.modelDirectory() / L"空类别.txt";
                            // Labels are optional; loading a model must not require write permission.

                            int rc = sagaOnnxCreate(onnx.c_str(), txt.c_str(), true);
                            if (rc != 0)
                            {
                                const std::string detail = utf8ToAnsi(saga::onnx_last_error());
                                runtime_log::write("[infer] ONNX 加载失败：%s", detail.c_str());
                                failModel("ONNX 模型加载失败：\n" + detail +
                                    "\n\n若提示 onnxruntime.dll 不兼容，请完整替换新版程序及配套 DLL，不能只替换 EXE。");
                                continue;
                            }
                            modelReady = true;
                        }
                        else
                        {
                            failModel("模型的 .onnx 文件不存在或无法访问。");
                            continue;
                        }
                    }
                    else if (engineWanted == 3)
                    {
                        const auto enginePath = g.modelDirectory() / file_paths::wide(req + ".trt");
                        if (!fileExists(enginePath)) {
                            failModel("模型的 .trt 文件不存在或无法访问，请先在本机用 ONNX转TRT工具 转换。");
                            continue;
                        }
                        if (saga::trt_create(enginePath.c_str()) != 0) {
                            runtime_log::write("[infer] TensorRT load failed: %s", utf8ToAnsi(saga::trt_last_error()).c_str());
                            failModel("N卡专用模型加载失败：\n" + modelError());
                            continue;
                        }
                        runtime_log::write("[infer] TensorRT model ready: %s", req.c_str());
                        modelReady = true;
                    }
                }
                if (modelReady) {
                    std::lock_guard<std::mutex> selection(g.modelMutex);
                    if (g.modelName != req || g.engine != engineWanted) continue;
                    g.modelStatus = model_status::State::Ready;
                    runtime_log::write("[infer] 模型加载完成：引擎=%d，模型=%s", engineWanted, req.c_str());
                }
            } catch (const std::exception& error) {
                failModel("读取或加载模型时发生异常：" + utf8ToAnsi(error.what()));
                continue;
            }
        }
        // Never invoke a failed or incomplete model. Existing ONNX/NCNN models
        // previously marked a failed load as loaded and could use a null object.
        if (!modelReady) { sleepMs(50); continue; }

        // Validate/load the model even if the capture device has not produced
        // its first frame (or failed to start). A missing model must be reported.
        if (!directCapture) {
            EnterCriticalSection(&g_frameLock);
            const bool freshFrame = waitForFrameSequence(g_publishedFrameReady,
                g_frameLock, g_frameSeq, localSeq, 50);
            if (freshFrame) {
                localFrame = g_frame; localSeq = g_frameSeq; inputFrameTime = g_lastFrameTime.load();
                observationTimeMs = frameClockMs() - (std::max)(0LL, nowMs() - inputFrameTime);
            }
            LeaveCriticalSection(&g_frameLock);
            if (!freshFrame || localFrame.empty() || g.inferPaused.load() || g.engine != engineWanted) continue;
        }

        if (modelGroup) {
            if (!g.aimPhysicalDown || (!directCapture && nowMs() - inputFrameTime > 125)) {
                requestedSize = searchSize;
                adaptiveRange.reset();
            }
        }

        cv::Mat decoded;
        if (!directCapture && (modelGroup || fullScreenSearch)) {
            encoded_image::BgrView view;
            if (encoded_image::topDownBgr(localFrame.data(), localFrame.size(), view))
                decoded = cv::Mat(view.height, view.width, CV_8UC3, localFrame.data() + view.offset, view.stride);
            else {
                try { decoded = cv::imdecode(localFrame, cv::IMREAD_COLOR); }
                catch (const cv::Exception&) { clearInferenceResult(); continue; }
            }
            const int required = modelGroup ? searchSize : wide_search::tileSize;
            if (decoded.cols < required || decoded.rows < required) {
                if (!remoteSizeWarned) runtime_log::write("[adaptive] UDP 输入必须至少为 %dx%d，当前 %dx%d", required, required, decoded.cols, decoded.rows);
                remoteSizeWarned = true;
                clearInferenceResult(); sleepMs(10); continue;
            }
            remoteSizeWarned = false;
        }
        const int nextSize = modelGroup ? requestedSize : fullScreenSearch ? wide_search::tileSize :
            directCapture ? g.manualCropSize.load() : g.imgSize.load();
        const bool nextWide = fullScreenSearch && nextSize == wide_search::tileSize;
        const int remoteWidth = nextWide && !directCapture ? (std::min)(decoded.cols, wide_search::maxWidth) : nextSize;
        if (nextSize != activeSize || nextWide != activeWide || directCapture != activeDirect ||
            (!directCapture && activeWidth != remoteWidth)) {
            if (modelGroup && nextSize != activeSize && selectVariant(nextSize) != 0) {
                failModel("无法切换到 " + std::to_string(nextSize) + " 档模型：" + modelError()); continue;
            }
            std::lock_guard<std::mutex> selection(g.modelMutex);
            if (g.modelName != req || g.engine != engineWanted || g.inferPaused || g.inferenceEpoch != inferenceEpoch) continue;
            const int nextWidth = directCapture ? (nextWide ? captureSetRegion(wide_search::maxWidth, nextSize) :
                (captureSetCrop(nextSize) ? nextSize : 0)) : remoteWidth;
            if (!nextWidth) { clearInferenceResult(); sleepMs(2); continue; }
            const double shiftX = (nextWidth - (activeWidth ? activeWidth : nextWidth)) * 0.5;
            const double shiftY = (nextSize - (activeSize ? activeSize : nextSize)) * 0.5;
            for (int i = 0; i < lockMem.count; ++i) { lockMem.part[i].x += shiftX; lockMem.part[i].y += shiftY; }
            const bool centeredResize = modelGroup && activeSize && nextSize != activeSize &&
                directCapture == activeDirect;
            if (directCapture != activeDirect) hasMovementTarget = false;
            clearVisualResult();
            // A centered crop translates box coordinates, but preserves mouse
            // counts. Carry the pending relative movement across this resize only.
            EnterCriticalSection(&g_moveLock);
            const auto previousEpoch = inferenceEpoch;
            inferenceEpoch = ++g.inferenceEpoch;
            if (centeredResize && g.moveEpoch == previousEpoch) {
                g.moveEpoch = inferenceEpoch;
            } else {
                resetMoveCounts();
                g.moveDx = g.moveDy = 0;
            }
            LeaveCriticalSection(&g_moveLock);
            lastInferenceEpoch = inferenceEpoch;

            motion.reset(); // A crop/model switch changes the observation coordinate system.
            activeSize = nextSize; activeWidth = nextWidth; activeWide = nextWide; activeDirect = directCapture;
            g.imgSize = nextSize; g.imgWidth = nextWidth;
        }

        // ---------------- 帧率统计（每 100 次）----------------
        // Timeouts are not inference frames; acquire before counting a sample.
        if (directCapture && !captureAcquire(captureFrame, captureSequence, 50)) continue;
        if (directCapture) {
            inputFrameTime = g_lastFrameTime.load();
            observationTimeMs = captureFrame.timestampMs > 0 ? captureFrame.timestampMs : frameClockMs();
        }
        if (g.engine != engineWanted || g.inferPaused.load() || g.inferenceEpoch != inferenceEpoch) {
            captureFrame = {};
            continue;
        }
        const bool mismatchedFrame = directCapture &&
            (captureFrame.width != activeWidth || captureFrame.height != activeSize);
        // Capture restart can reset the published geometry. Only the repair path
        // takes the model lock, and a manual crop may have committed while waiting.
        if (mismatchedFrame || g.imgSize != activeSize || g.imgWidth != activeWidth) {
            std::lock_guard<std::mutex> geometryLock(g.modelMutex);
            if (g.engine != engineWanted || g.inferPaused || g.inferenceEpoch != inferenceEpoch) continue;
            if (mismatchedFrame) {
                captureFrame = {};
                const int width = activeWide ? captureSetRegion(wide_search::maxWidth, activeSize) :
                    (captureSetCrop(activeSize) ? activeSize : 0);
                if (width && width != activeWidth) {
                    activeWidth = width; g.imgWidth = width;
                    lockMem = {}; hasMovementTarget = false; motion.reset(); clearInferenceResult();
                }
                continue;
            }
            g.imgSize = activeSize; g.imgWidth = activeWidth;
        }
        const int frameSize = activeSize, frameWidth = activeWidth;
        const float targetConfidence=confidence_calibration::effective(settings.conf,modelGroup?activeSize:0);
        accuracy=confidence_calibration::inferenceFloor(targetConfidence,settings.crossClass>0);
        detectCount++;
        if (detectCount >= 100)
        {
            double statMs = runTimer.ms();
            if (statMs > 0) g.inferFps = roundToInt(100000.0 / statMs);
            detectCount = 0;
            runTimer.start();
        }

        // ---------------- 推理 ----------------
        inferTimer.start();
        if (firstInference) runtime_log::write("[infer] 模型已就绪，开始首次推理：引擎=%d", engineWanted);
        int n;
        const auto detect = engineWanted == 1 ? ncnnDetectBgr : engineWanted == 2 ? onnxDetectBgr : trtDetectBgr;
        if (directCapture) {
            n = activeWide ? wide_search::detect(captureFrame.bmp + 54, frameWidth, frameSize,
                captureFrame.stride, accuracy, settings.nms, objs, detect) :
                detect(captureFrame.bmp + 54, frameWidth, frameSize, captureFrame.stride, accuracy, settings.nms, objs);
        } else if (modelGroup || fullScreenSearch) {
            const auto roi = decoded(cv::Rect((decoded.cols-frameWidth)/2, (decoded.rows-frameSize)/2, frameWidth, frameSize));
            n = activeWide ? wide_search::detect(roi.data, roi.cols, roi.rows, roi.step, accuracy, settings.nms, objs, detect) :
                detect(roi.data, roi.cols, roi.rows, roi.step, accuracy, settings.nms, objs);
        } else if (engineWanted == 1) {
            n = sagaNcnnDetect(localFrame.data(), (int)localFrame.size(), accuracy, settings.nms, objs);
        } else if (engineWanted == 2) {
            n = sagaOnnxDetect(localFrame.data(), (int)localFrame.size(), accuracy, settings.nms, objs);
        } else {
            n = saga::trt_detect(localFrame.data(), (int)localFrame.size(), accuracy, settings.nms, objs);
        }
        const double measuredInferCost=inferTimer.ms();
        captureFrame = {};
        const double inferCost = measuredInferCost;      // 亚毫秒精度，界面换算显示用帧率
        if (firstInference) {
            runtime_log::write("[infer] 首次推理返回：引擎=%d，结果=%d，耗时=%.3fms", engineWanted, n, inferCost);
            firstInference = false;
        }
        if (profileTrt && n >= 0) {
            const auto timing = trtLastTiming();
            ++profileFrames; profileTotal += inferCost;
            profilePre += timing.preprocessMs; profileSubmit += timing.submitMs;
            profileWait += timing.waitMs; profilePost += timing.postprocessMs;
            profileGpu += timing.gpuMs;
            const auto tick = GetTickCount64();
            if (tick - profileTick >= 5000) {
                const double count = double(profileFrames);
                runtime_log::write("[trt-perf] frames=%u total=%.3f pre=%.3f submit=%.3f wait=%.3f post=%.3f gpu=%.3f ms graph=%d blocking=%d",
                    profileFrames, profileTotal/count, profilePre/count, profileSubmit/count,
                    profileWait/count, profilePost/count, profileGpu/count,
                    int(timing.graphActive), int(timing.blockingSync));
                profileFrames = 0; profileTotal = profilePre = profileSubmit =
                    profileWait = profilePost = profileGpu = 0; profileTick = tick;
            }
        }
        // A model/engine change during inference must not publish the old result.
        if (g.engine != engineWanted || g.inferPaused.load() ||
            g.inferenceEpoch != inferenceEpoch || g.selectedModelName() != req) continue;
        g.inferMs = (int)inferCost;
        g.inferMsPrecise = inferCost;
        g.resultFrameTime = inputFrameTime;
        if (n < 0 && modelGroup) {
            clearInferenceResult();
            runtime_log::write("[adaptive] 推理失败：模型组=%s，尺寸=%d，%s", req.c_str(), activeSize, modelError().c_str());
            groupSizes.erase(std::remove(groupSizes.begin(), groupSizes.end(), activeSize), groupSizes.end());
            requestedSize = searchSize = adaptive_capture::largestSize(groupSizes);
            adaptiveRange.reset();
            if (!searchSize) {
                failModel("模型组已没有可用尺寸：" + modelError());
            }
            continue;
        }
        if (n < 0) {
            failModel("推理失败，错误码：" + std::to_string(n) + "\n" + modelError());
            continue;
        }
        if (n > 99) n = 99;
        // One threshold snapshot governs inference, display and target selection.
        // Keep the fixed crosshair threshold even when target
        // compensation becomes lower than it.
        int accepted=0;
        for(int i=0;i<n;++i) {
            if(confidence_calibration::accepts(objs[i].prob,objs[i].label+1,settings.crossClass,targetConfidence))
                objs[accepted++]=objs[i];
        }
        n=accepted;

        // ---------------- 画框数据 ----------------
        if (g.showImg.load())
        {
            int bi = 0;
            for (int i = 0; i < n; ++i)
            {
                int cls = objs[i].label + 1;
                if (cls < 1 || cls > 10) continue;
                if (!g.classEnabled[cls - 1]) continue;
                drawSnapshot[bi].color = g.classColor[cls - 1];
                drawSnapshot[bi].category = cls;
                drawSnapshot[bi].confidence = objs[i].prob;
                // 原版 二维画框_数组 是整数型数组，写入小数型矩形会四舍五入
                drawSnapshot[bi].x1 = roundToInt(objs[i].x);
                drawSnapshot[bi].y1 = roundToInt(objs[i].y);
                drawSnapshot[bi].x2 = roundToInt(objs[i].x + objs[i].width);
                drawSnapshot[bi].y2 = roundToInt(objs[i].y + objs[i].height);
                ++bi;
                if (bi >= 99) break;
            }
            EnterCriticalSection(&g_drawLock);
            std::memcpy(g.boxes, drawSnapshot, (size_t)bi * sizeof(DrawBox));
            if (bi < 99) g.boxes[bi] = {}; // Renderer stops at the first empty entry.
            g.canDraw = true;
            g.drawSize = frameSize;
            g.drawWidth = frameWidth;
            LeaveCriticalSection(&g_drawLock);
        }

        // Read one complete profile for this frame. Clear target memory
        // when keys or settings change so the previous ordering cannot hold the lock.
        const auto profileSnapshot = g.aimProfiles.active();
        const auto& profile = profileSnapshot.profile;
        if (lastProfileToken != profileSnapshot.token) {
            lockMem = {};
            hasMovementTarget = false;
            motion.reset();
            adaptiveRange.reset();

            prevNearestRange = 0;
            nearestX = nearestY = 0;
            lastProfileToken = profileSnapshot.token;
        }

        // ---------------- 鼠标中心点（准星）----------------
        int idx = 0;
        int crossCount = 0;
        int centerX = roundToInt(frameWidth * 0.5);
        int centerY = roundToInt(frameSize * 0.5);
        double moveCenterX = frameWidth * 0.5;
        double moveCenterY = frameSize * 0.5;

        if (settings.crossClass > 0 && g.crossTrack.load())
        {
            for (int i = 0; i < n; ++i)
            {
                int cls = objs[i].label + 1;
                if (cls < 1 || cls > 10) continue;
                if (cls == settings.crossClass)
                {
                    crossCount++;
                    if (crossCount >= 2)          // 有且只有 1 个才采用
                    {
                        centerX = roundToInt(frameWidth * 0.5);
                        centerY = roundToInt(frameSize * 0.5);
                        moveCenterX = frameWidth * 0.5;
                        moveCenterY = frameSize * 0.5;
                        break;
                    }
                    // 原版：局_鼠标中心点X ＝ (x ＋ x ＋ 宽度) × 0.5，小数赋给整数型 → 四舍五入
                    centerX = roundToInt(((double)objs[i].x + objs[i].x + objs[i].width) * 0.5);
                    centerY = roundToInt(((double)objs[i].y + objs[i].y + objs[i].height) * 0.5);
                    moveCenterX = (double)objs[i].x + (double)objs[i].width * 0.5;
                    moveCenterY = (double)objs[i].y + (double)objs[i].height * 0.5;
                }
            }
        }

        // ---------------- 构建锁定目标数组 ----------------
        idx = 0;
        for (int i = 0; i < n; ++i)
        {
            int cls = objs[i].label + 1;
            if (cls < 1 || cls > 10) continue;
            if (objs[i].prob < targetConfidence) continue;
            if (!g.classEnabled[cls - 1]) continue;

            int tx = roundToInt(((double)objs[i].x + objs[i].x + objs[i].width) * 0.5) - centerX;
            int ty = roundToInt(((double)objs[i].y + objs[i].y + objs[i].height) * 0.5) - centerY;

            double dist = std::sqrt((double)tx * tx + (double)ty * ty);

            float rx1 = objs[i].x, ry1 = objs[i].y;
            float rx2 = objs[i].x + objs[i].width, ry2 = objs[i].y + objs[i].height;
            float rh = objs[i].height;

            LockTarget t;
            t.category=cls;
            t.moveX = (double)objs[i].x + (double)objs[i].width * 0.5 - moveCenterX;
            t.moveY = (double)objs[i].y + (double)objs[i].height * 0.5 - moveCenterY;
            if (cls == profile.prioLock)
            {
                if (profile.prioLockPos > 50) ty = roundToInt(ty + rh * std::fabs((double)(profile.prioLockPos - 50)) * 0.01);
                if (profile.prioLockPos < 50) ty = roundToInt(ty - rh * std::fabs((double)(profile.prioLockPos - 50)) * 0.01);
                t.lockType = 1;
                t.moveY += (double)rh * (profile.prioLockPos - 50) * 0.01;
            }
            else if (cls == profile.secondLock)
            {
                if (profile.secondLockPos > 50) ty = roundToInt(ty + rh * std::fabs((double)(profile.secondLockPos - 50)) * 0.01);
                if (profile.secondLockPos < 50) ty = roundToInt(ty - rh * std::fabs((double)(profile.secondLockPos - 50)) * 0.01);
                t.lockType = 2;
                t.moveY += (double)rh * (profile.secondLockPos - 50) * 0.01;
            }
            else if (cls == profile.thirdLock)
            {
                if (profile.thirdLockPos > 50) ty = roundToInt(ty + rh * std::fabs((double)(profile.thirdLockPos - 50)) * 0.01);
                if (profile.thirdLockPos < 50) ty = roundToInt(ty - rh * std::fabs((double)(profile.thirdLockPos - 50)) * 0.01);
                t.lockType = 3;
                t.moveY += (double)rh * (profile.thirdLockPos - 50) * 0.01;
            }
            else
            {
                t.lockType = 99;
            }

            t.normRatio = normRatioRel(centerX, centerY, roundToInt(rx1), roundToInt(ry1), roundToInt(rx2), roundToInt(ry2));
            t.distance = dist;
            t.lockX = tx;
            t.lockY = ty;
            t.rect.x = rx1; t.rect.y = ry1; t.rect.width = objs[i].width; t.rect.height = rh;
            t.conf = objs[i].prob;

            targets[idx++] = t;
            if (idx >= 99) break;
        }

        if (g.aimKeyDown.load() && idx != 0)
        {
            g.lastDetectTime = nowMs();
            g.screenshotWake.notify();
        }

        // ---------------- 选靶：同人物聚类 + 锁定粘滞（逻辑在 AimLock.h）----------------
        for (int i = 0; i < idx; ++i)
        {
            const LockTarget& t = targets[i];
            cand[i].x = t.rect.x;
            cand[i].y = t.rect.y;
            cand[i].w = t.rect.width;
            cand[i].h = t.rect.height;
            cand[i].dx = t.lockX;
            cand[i].dy = t.lockY;
            cand[i].distance = t.distance;
            cand[i].normRatio = t.normRatio;
            cand[i].conf = t.conf;
            cand[i].lockType = t.lockType;
        }
        aimlock::Params lockParam;
        lockParam.lockRange = profile.lockRange;
        lockParam.prevNearestRange = prevNearestRange;
        lockParam.moveInBox = profile.moveInBox;
        const bool aimHeld = g.aimKeyDown.load();
        const bool canMove = aimHeld && coefficient_move::finite(profile.moveFactor) && profile.moveFactor > 0;
        std::uint64_t dispatched = 0;
        coefficient_move::Point totals;
        if (canMove) {
            lockParam.holdFrames = 0; // A visible replacement can take over on this frame.
            if (idx > 0) {
                EnterCriticalSection(&g_moveLock);
                dispatched = g.moveDispatchSequence.load(std::memory_order_relaxed);
                totals = {double(g.moveDispatchedX), double(g.moveDispatchedY)};
                LeaveCriticalSection(&g_moveLock);
                if (hasMovementTarget) {
                    lockParam.moveX = totals.x - previousTotals.x;
                    lockParam.moveY = totals.y - previousTotals.y;
                }
                previousTotals = totals;
            }
        }
        const auto picked = aimlock::select(cand, idx, lockParam, lockMem);
        const LockTarget* target = picked.index >= 0 ? &targets[picked.index] : nullptr;
        if (!canMove || !target) {
            motion.reset();
            hasMovementTarget = false;
        }

        // 注意：nearestX/nearestY 必须跨迭代保持（原版 局_最近距离x/y 是子程序级局部变量）。
        // 没选到目标时不清零，"上一次最近范围" 与画板上的锁定十字线才不会缩回中心。
        if (target)
        {
            nearestX = target->lockX;
            nearestY = target->lockY;
            g.nearestDist = roundToInt(target->distance);
            g.prioRatio = target->normRatio;
        }
        else
        {
            // No current target: revoke any unconsumed movement from an older frame.
            clearPendingMove();
            g.nearestDist = 0;
        }

        if (modelGroup) {
            const auto box = target ? adaptive_capture::TargetBox{target->rect.x - (frameWidth-frameSize)*0.5, target->rect.y,
                target->rect.width, target->rect.height} : adaptive_capture::TargetBox{};
            requestedSize = adaptiveRange.nextSize(g.aimPhysicalDown.load(), target != nullptr,
                target ? target->lockX : 0, target ? target->lockY : 0, box, frameSize, groupSizes);
        }

        g.boxDx = nearestX;
        g.boxDy = nearestY;
        prevNearestRange = roundToInt(std::sqrt((double)nearestX * nearestX + (double)nearestY * nearestY));

        // ---------------- 扳机 + 移动 ----------------
        // 【修复点】原版只在"选到目标"分支里清 扳机开火，没目标时会残留上一帧
        // 的真值导致持续开火；这里统一先清零。
        g.triggerFire = false;
        g.triggerEpoch = inferenceEpoch;

        if (target)
        {
            const double crossRatio = target->normRatio;

            if (crossCount == 1 && g.crossTrack.load() && settings.crossTrigger)
            {
                g.prioRatio = crossRatio;
                if (crossRatio < (double)settings.triggerRange && crossRatio > 0) g.triggerFire = true;
            }

            if (settings.centerTrigger)
            {
                g.prioRatio = crossRatio;
                if (crossRatio < (double)settings.triggerRange && crossRatio > 0) g.triggerFire = true;
            }

            if (!canMove) {
                clearPendingMove();
                continue;
            }
            const bool inCenter = target->lockType == 1 &&
                crossRatio > 0 && crossRatio <= (double)profile.centerRange / 100.0;
            hasMovementTarget = true;
            const coefficient_move::Point error{target->moveX, target->moveY};
            const auto compensation = motion.update(profile.speedCompensationX, profile.speedCompensationY,
                error, lockMem, picked.sameTarget, observationTimeMs, measuredInferCost, dispatched, totals);
            if (inCenter && !motion.leading()) {
                clearPendingMove();
                continue;
            }

            const auto move = speed_compensation::calculate(error, profile.moveFactor, compensation,
                motion.leadOffset(), motion.feedForward());
            publishMove(move, profile.moveFactor, profileSnapshot.token, inferenceEpoch,
                        inputFrameTime, picked.sameTarget);
        }


        // The next iteration waits for a fresh frame; no fixed per-frame delay.
    }
}
