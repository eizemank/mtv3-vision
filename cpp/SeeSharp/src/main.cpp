// SeeSharp — composition root (по образцу main.py из SeeSharpPy):
//   1. Конфиг  2. Процессор через фабрику  3. ProcessingManager
//   4. IFrameSource  5. Sink  6. Pipeline.start()
//
// MTV3_BOARD (CMake-опция): источник — shm-ринг демона mtv3_cam_daemon --shm,
// sink — headless (fps-лог, позже — отправка метаданных). Десктоп: камера,
// imshow + запись combined.avi (TEST CODE).

#include <chrono>
#include <algorithm>
#include <cmath>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <opencv2/opencv.hpp>

#include "config/config_reader.hpp"
#include "platform/hw_jpeg.hpp"
#include "pipeline/pipeline.hpp"
#include "processing/processing_manager.hpp"
#include "transport/uart_rx_log.hpp"
#include "transport/uart_tx_log.hpp"

#if defined(MTV3_BOARD) || defined(RASPBERRY_CM5)
#include "system/system_admin.hpp"
#endif
#if defined(MTV3_BOARD) || defined(RASPBERRY_CM5) || defined(HOST_WEB_UI)
#include "transport/transport_manager.hpp"
#include "training/training_service.hpp"
#include "diagnostics/self_test.hpp"
#endif

#if defined(MTV3_BOARD) || defined(RASPBERRY_CM5) || defined(HOST_WEB_UI)
#include "platform/socket.hpp"
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

#ifdef __GLIBC__
#include <malloc.h>
#endif
#include <atomic>
#include <cstdio>
#include <condition_variable>
#include <fstream>
#include <functional>
#include <sstream>
#include <thread>
#include <utility>
#endif

#ifdef MTV3_BOARD
#include "pipeline/shm_source.hpp"
#include "platform/lens_focus.hpp"
#include "platform/camera_controls.hpp"
#elif defined(HOST_WEB_UI)
#ifdef HOST_CAMERA_SOURCE
#include "pipeline/camera_source.hpp"
#else
#include "pipeline/synthetic_source.hpp"
#endif
#else
#include "pipeline/camera_source.hpp"
#endif

// путь к конфигу (--config); по умолчанию рядом с бинарником (cwd)
static std::string gConfigPath = "config.json";

// Каталог конфига: относительные пути моделей/датасетов считаются от него
static std::filesystem::path configDirectory()
{
    std::error_code error;
    std::filesystem::path configPath = std::filesystem::absolute(gConfigPath, error);
    if (error)
        configPath = gConfigPath;
    return configPath.parent_path();
}

static nlohmann::json runtimeConfig(nlohmann::json config)
{
    const std::filesystem::path directory = configDirectory();
    for (const char* section : {"object_detection", "classification"})
    {
        auto params = config.find(section);
        if (params == config.end() || !params->is_object())
            continue;
        for (const char* key : {"model_onnx", "model_rknn", "class_names_file"})
        {
            auto value = params->find(key);
            if (value == params->end() || !value->is_string())
                continue;
            std::filesystem::path path = value->get<std::string>();
            if (!path.empty() && path.is_relative())
                *value = (directory / path).lexically_normal().string();
        }
    }
    return config;
}

#if defined(MTV3_BOARD) || defined(RASPBERRY_CM5) || defined(HOST_WEB_UI)
// Время изменения файла в тиках файловой системы (0 — файла нет)
static int64_t cfgMtime(const std::string& path)
{
    std::error_code error;
    const auto time = std::filesystem::last_write_time(path, error);
    return error ? 0 : static_cast<int64_t>(time.time_since_epoch().count());
}

// применение конфига к живому конвейеру (ставится в main); "" = успех
static std::function<std::string(const nlohmann::json&)> gApply;
// диагностика текущего детектора для редактора связанных объектов (/blobs.json)
static std::function<nlohmann::json()> gDiagnostics;

// Транспорты пересоздаются при смене секции transports (web UI, вахтёр).
// Пересоздаёт отдельный поток: gApply зовёт и рабочий поток DXL (смена
// детектора контроллером), а он не может уничтожить сам себя.
static std::mutex gTransportsMutex;
static std::condition_variable gTransportsChanged;
static std::shared_ptr<TransportManager> gTransports;
static nlohmann::json gTransportsSection;       // с чем создан/заказан gTransports
static nlohmann::json gTransportsPending;       // конфиг для пересоздания
static bool gTransportsReloadPending = false;

static std::shared_ptr<TransportManager> currentTransports()
{
    std::lock_guard<std::mutex> lock(gTransportsMutex);
    return gTransports;
}

static void requestTransportReload(const nlohmann::json& config)
{
    const nlohmann::json section = config.value("transports", nlohmann::json::object());
    std::lock_guard<std::mutex> lock(gTransportsMutex);
    if (section == gTransportsSection)
        return;
    gTransportsSection = section;
    gTransportsPending = config;
    gTransportsReloadPending = true;
    gTransportsChanged.notify_all();
}

// Запросы вида "GET /path " — длина префикса считается компилятором
template <size_t N>
static bool startsWith(const std::string& text, const char (&prefix)[N])
{
    return text.compare(0, N - 1, prefix) == 0;
}
// mtime config.json после нашего собственного сохранения: вахтёр не должен
// перечитывать (и пересоздавать детектор) то, что сервер только что применил
static std::atomic<int64_t> gOwnSaveMtime{0};
static std::mutex gPreviewMutex;
static std::condition_variable gPreviewInputReady;
static std::condition_variable gPreviewJpegReady;
static cv::Mat gPreviewSourceFrame;
static cv::Mat gPreviewResultFrame;
static std::string gPreviewSourceJpeg;
static std::string gPreviewResultJpeg;
static uint64_t gPreviewInputSequence = 0;
static uint64_t gPreviewJpegSequence = 0;
static bool gPreviewRunning = false;
static bool gPreviewEnabled = true;
static int gPreviewJpegQuality = 75;
static int gPreviewMaxFps = 15;
static int gPreviewMaxWidth = 960;
static std::chrono::steady_clock::time_point gPreviewNextFrame{};
static std::thread gPreviewThread;
static std::atomic<int> gPreviewClients{0};
enum PreviewStream { Result, Source0, Source1 };
static std::atomic<int> gPreviewStreamClients[3]{};
static std::string gSource1Jpeg;
static uint64_t gSource1Sequence = 0;
#ifdef MTV3_BOARD
static std::thread gSource1Thread;
static std::thread gFocus1Thread;
static CameraCorrection gCamera1Correction;

static CameraCorrection secondaryCorrection(const nlohmann::json& general)
{
    GeneralParams p{};
    parseImageCorrection(general.value("camera1", nlohmann::json::object()), p);
    return CameraCorrection(p);
}
static std::condition_variable gSource1Wanted;
#endif
#if defined(MTV3_BOARD) || defined(RASPBERRY_CM5)
static std::unique_ptr<SystemAdmin> gSystemAdmin;
#endif
// режим обучения нейросети: страница /train и API /train/api/*
static std::unique_ptr<TrainingService> gTraining;
// Конфигурация, с которой сейчас работает конвейер (последняя успешно
// применённая). После «Применить» без «Сохранить» она отличается от
// config.json; по ней страница обучения показывает работающую модель.
static std::mutex gLiveConfigMutex;
static nlohmann::json gLiveConfig;

// Основа для правок, которые применяются и сразу сохраняются (развёртывание
// модели, смена детектора по DXL): действующая конфигурация, чтобы изменения,
// применённые без «Сохранить», не терялись. Если её ещё нет — config.json.
static nlohmann::json liveConfigOrFile()
{
    {
        std::lock_guard<std::mutex> lock(gLiveConfigMutex);
        if (gLiveConfig.is_object())
            return gLiveConfig;
    }
    std::ifstream input(gConfigPath);
    nlohmann::json config;
    input >> config;
    return config;
}

static void configurePreview(const nlohmann::json& config)
{
    std::lock_guard<std::mutex> lock(gPreviewMutex);
    const auto preview = config.value("web_preview", nlohmann::json::object());
    gPreviewEnabled = preview.value("enabled", true);
    gPreviewJpegQuality = std::max(30, std::min(preview.value("jpeg_quality", 75), 95));
    gPreviewMaxFps = std::max(1, std::min(preview.value("max_fps", 15), 30));
    gPreviewMaxWidth = std::max(160, std::min(preview.value("max_width", 960), 1920));
    gPreviewNextFrame = {};
    gPreviewJpegReady.notify_all();
#ifdef MTV3_BOARD
    gSource1Wanted.notify_all();
#endif
}

static void updatePreview(const cv::Mat& source, const cv::Mat& result)
{
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(gPreviewMutex);
    if (!gPreviewEnabled || gPreviewClients.load() == 0 || now < gPreviewNextFrame)
        return;
    // Срок следующего кадра отсчитывается от прошлого срока, а не от "сейчас":
    // иначе при лимите, близком к частоте камеры, дрожание прихода кадров
    // выбрасывает каждый третий (30 кадр/с превращались в 20).
    gPreviewNextFrame = std::max(
        gPreviewNextFrame + std::chrono::milliseconds(1000 / gPreviewMaxFps), now);
    gPreviewSourceFrame = source.clone();
    gPreviewResultFrame = result.clone();
    ++gPreviewInputSequence;
    gPreviewInputReady.notify_one();
}

static cv::Mat resizePreview(const cv::Mat& frame, int maxWidth)
{
    if (frame.cols <= maxWidth)
        return frame;
    cv::Mat resized;
    const double scale = static_cast<double>(maxWidth) / frame.cols;
    cv::resize(frame, resized, {maxWidth, std::max(1, cvRound(frame.rows * scale))},
               0.0, 0.0, cv::INTER_LINEAR);  // INTER_AREA на Cortex-A7 дороже самого JPEG
    return resized;
}

static std::string encodePreview(HwJpegEncoder& hardware, const cv::Mat& frame,
                                 int maxWidth, int quality)
{
    if (frame.empty())
        return {};
    // Аппаратный путь (RGA + VEPU2 на MTV3); при отказе — программный ниже.
    std::string hardwareJpeg;
    if (hardware.encode(frame, maxWidth, quality, hardwareJpeg))
        return hardwareJpeg;
    const cv::Mat resized = resizePreview(frame, maxWidth);
    std::vector<uchar> encoded;
    const std::vector<int> encodeParams{cv::IMWRITE_JPEG_QUALITY, quality};
    if (!cv::imencode(".jpg", resized, encoded, encodeParams))
        return {};
    return std::string(reinterpret_cast<const char*>(encoded.data()), encoded.size());
}

static void previewEncoderLoop()
{
    uint64_t consumedSequence = 0;
    HwJpegEncoder hardware;
    // Поток без зрителей кодируется раз в секунду, чтобы /source.jpg и
    // /preview.jpg не отдавали устаревший кадр; со зрителями — каждый кадр.
    std::chrono::steady_clock::time_point idleEncode[2]{};
    const auto wanted = [&](int stream) {
        const auto now = std::chrono::steady_clock::now();
        if (gPreviewStreamClients[stream].load() == 0 && now < idleEncode[stream])
            return false;
        idleEncode[stream] = now + std::chrono::seconds(1);
        return true;
    };
    for (;;)
    {
        cv::Mat source;
        cv::Mat result;
        int quality;
        int maxWidth;
        uint64_t sequence;
        {
            std::unique_lock<std::mutex> lock(gPreviewMutex);
            gPreviewInputReady.wait(lock, [&] {
                return !gPreviewRunning || gPreviewInputSequence != consumedSequence;
            });
            if (!gPreviewRunning)
                return;
            source = gPreviewSourceFrame;
            result = gPreviewResultFrame;
            quality = gPreviewJpegQuality;
            maxWidth = gPreviewMaxWidth;
            sequence = gPreviewInputSequence;
        }
        std::string sourceJpeg;
        std::string resultJpeg;
        if (wanted(1))
            sourceJpeg = encodePreview(hardware, source, maxWidth, quality);
        if (wanted(0))
            resultJpeg = encodePreview(hardware, result, maxWidth, quality);
        {
            std::lock_guard<std::mutex> lock(gPreviewMutex);
            if (!sourceJpeg.empty())
                gPreviewSourceJpeg = std::move(sourceJpeg);
            if (!resultJpeg.empty())
                gPreviewResultJpeg = std::move(resultJpeg);
            consumedSequence = sequence;
            gPreviewJpegSequence = sequence;
        }
        gPreviewJpegReady.notify_all();
    }
}

#ifdef MTV3_BOARD
// Sample both camera pipelines without needing MJPEG viewers or moving the lenses.
// Evaluate trial offsets locally so failed measurements never change the live video.
static nlohmann::json equalizeBrightness()
{
    static std::mutex measuring;
    std::unique_lock<std::mutex> busy(measuring, std::try_to_lock);
    if (!busy) return {{"error", "busy"}};
    const auto general = liveConfigOrFile().at("general_params");
    const auto secondary = general.value("camera1", nlohmann::json::object());
    GeneralParams reference{}, candidate{};
    parseImageCorrection(general, reference);
    parseImageCorrection(secondary, candidate);
    const CameraCorrection first(reference);
    ShmSource a("/dev/shm/mtv3cam", 350, false), b("/dev/shm/mtv3cam1", 350, false);
    auto luminance = [](const cv::Mat& frame, const CameraCorrection& correction) {
        cv::Mat sample;
        cv::resize(frame, sample, {192, 144}, 0, 0, cv::INTER_NEAREST);
        correction.apply(sample);
        const auto mean = cv::mean(sample);
        return .114 * mean[0] + .587 * mean[1] + .299 * mean[2];
    };
    for (int attempt = 0; attempt < 4; ++attempt)
    {
        const CameraCorrection second(candidate);
        double left = 0, right = 0;
        for (int i = 0; i < 5; ++i)
        {
            cv::Mat frame0, frame1;
            if (!a.read(frame0) || !b.read(frame1)) return {{"error", "frames"}};
            left += luminance(frame0, first) / 5;
            right += luminance(frame1, second) / 5;
        }
        if (std::abs(left - right) <= 1.5)
        {
            std::lock_guard<std::mutex> lock(gLiveConfigMutex);
            auto& current = gLiveConfig.at("general_params");
            if (current != general) return {{"error", "changed"}};
            std::lock_guard<std::mutex> preview(gPreviewMutex);
            current["camera1"]["brightness"] = candidate.brightness;
            gCamera1Correction = second;
            return {{"brightness", candidate.brightness}, {"camera0", left}, {"camera1", right}};
        }
        candidate.brightness = std::clamp(std::round(candidate.brightness + left - right), -255., 255.);
    }
    return {{"error", "unstable"}};
}

// Independent readers keep point measurements out of the detection and AF loops.
static std::string stereoSnapshot()
{
    static std::mutex capture;
    std::unique_lock<std::mutex> busy(capture, std::try_to_lock);
    if (!busy) return {};
    {
        std::lock_guard<std::mutex> lock(gPreviewMutex);
        if (!gPreviewEnabled) return {};
    }
    ShmSource a("/dev/shm/mtv3cam", 300, false), b("/dev/shm/mtv3cam1", 300, false);
    cv::Mat left, right, pair;
    uint32_t ta, tb;
    if (!a.readLuma(left, ta) || !b.readLuma(right, tb) || left.size() != right.size())
        return {};
    // Publication times are approximate. Reject pairs more than one frame apart.
    if (std::min(ta - tb, tb - ta) > 34) return {};
    cv::flip(right, right, -1);
    cv::hconcat(left, right, pair);
    std::vector<uchar> jpg;
    if (!cv::imencode(".jpg", pair, jpg, {cv::IMWRITE_JPEG_QUALITY, 94})) return {};
    return std::string(jpg.begin(), jpg.end());
}

// Autofocus must continue at capture cadence even with no MJPEG viewers.
static void secondaryFocusLoop()
{
    std::unique_ptr<ShmSource> camera;
    std::unique_lock<std::mutex> lock(gPreviewMutex);
    while (gPreviewRunning)
    {
        lock.unlock();
        const bool active = lensFocus().needsSecondary();
        if (active)
        {
            if (!camera)
                camera.reset(new ShmSource("/dev/shm/mtv3cam1", 300, false));
            cv::Mat luma;
            uint32_t timestamp;
            if (camera->readLuma(luma, timestamp))
                lensFocus().onFrame(luma, 1);
            else
            {
                camera.reset();
                lensFocus().secondaryUnavailable();
            }
        }
        else camera.reset();
        lock.lock();
        if (!camera)
            gSource1Wanted.wait_for(lock, std::chrono::milliseconds(200), [] { return !gPreviewRunning; });
    }
}

static void source1EncoderLoop()
{
    HwJpegEncoder hardware;
    std::unique_ptr<ShmSource> camera;
    std::unique_lock<std::mutex> lock(gPreviewMutex);
    while (gPreviewRunning)
    {
        if (!gPreviewStreamClients[Source1].load() || !gPreviewEnabled)
        {
            camera.reset();
            gSource1Jpeg.clear();
            gSource1Sequence = 0;
            gSource1Wanted.wait(lock, [] {
                return !gPreviewRunning || (gPreviewEnabled && gPreviewStreamClients[Source1].load());
            });
            continue;
        }
        const auto due = std::chrono::steady_clock::now() +
                         std::chrono::milliseconds(1000 / gPreviewMaxFps);
        const int quality = gPreviewJpegQuality, width = gPreviewMaxWidth;
        const auto correction = gCamera1Correction;
        lock.unlock();
        cv::Mat frame;
        std::string jpeg;
        try {
            if (!camera)
                camera.reset(new ShmSource("/dev/shm/mtv3cam1", 300, false));
            if (camera->read(frame))
            {
                cv::flip(frame, frame, -1); // Camera 1 is mounted upside down.
                correction.apply(frame);
                jpeg = encodePreview(hardware, frame, width, quality);
            }
        } catch (const cv::Exception& e) {
            std::cerr << "Camera 1 preview: " << e.what() << std::endl;
        }
        if (jpeg.empty())
            camera.reset();
        lock.lock();
        gSource1Jpeg = std::move(jpeg);
        ++gSource1Sequence;
        gPreviewJpegReady.notify_all();
        gSource1Wanted.wait_until(lock, due, [] {
            return !gPreviewRunning || !gPreviewStreamClients[Source1].load();
        });
    }
}
#endif

static void startPreviewEncoder()
{
    std::lock_guard<std::mutex> lock(gPreviewMutex);
    if (gPreviewRunning)
        return;
    gPreviewRunning = true;
    gPreviewThread = std::thread(previewEncoderLoop);
#ifdef MTV3_BOARD
    gSource1Thread = std::thread(source1EncoderLoop);
    gFocus1Thread = std::thread(secondaryFocusLoop);
#endif
}

static void stopPreviewEncoder()
{
    {
        std::lock_guard<std::mutex> lock(gPreviewMutex);
        gPreviewRunning = false;
    }
    gPreviewInputReady.notify_all();
    gPreviewJpegReady.notify_all();
#ifdef MTV3_BOARD
    gSource1Wanted.notify_all();
    if (gFocus1Thread.joinable())
        gFocus1Thread.join();
    if (gSource1Thread.joinable())
        gSource1Thread.join();
#endif
    if (gPreviewThread.joinable())
        gPreviewThread.join();
}

static bool getPreviewJpeg(bool source, std::string& jpeg, uint64_t* sequence = nullptr)
{
    std::lock_guard<std::mutex> lock(gPreviewMutex);
    const std::string& current = source ? gPreviewSourceJpeg : gPreviewResultJpeg;
    if (current.empty())
        return false;
    jpeg = current;
    if (sequence)
        *sequence = gPreviewJpegSequence;
    return true;
}

// nlohmann::json хранит ключи по алфавиту. Чтобы сохранение не перемешивало
// config.json (и вместе с ним порядок параметров в веб-интерфейсе), ключи
// записываются в том порядке, в каком они стоят в текущем файле; новые ключи
// добавляются в конец своего объекта.
static nlohmann::ordered_json preserveKeyOrder(const nlohmann::ordered_json& reference,
                                               const nlohmann::json& value)
{
    if (value.is_object())
    {
        nlohmann::ordered_json result = nlohmann::ordered_json::object();
        if (reference.is_object())
            for (auto it = reference.begin(); it != reference.end(); ++it)
                if (value.contains(it.key()))
                    result[it.key()] = preserveKeyOrder(it.value(), value[it.key()]);
        for (auto it = value.begin(); it != value.end(); ++it)
            if (!result.contains(it.key()))
                result[it.key()] = preserveKeyOrder(nlohmann::ordered_json(), it.value());
        return result;
    }
    if (value.is_array())
    {
        nlohmann::ordered_json result = nlohmann::ordered_json::array();
        for (size_t index = 0; index < value.size(); ++index)
            result.push_back(preserveKeyOrder(
                reference.is_array() && index < reference.size()
                    ? reference[index] : nlohmann::ordered_json(),
                value[index]));
        return result;
    }
    return nlohmann::ordered_json(value);
}

// Атомарная запись: tmp -> fsync -> rename. На flash важно: обрыв питания
// посреди записи не оставит обрезанный config.json.
static std::string saveConfigAtomic(const nlohmann::json& j)
{
    nlohmann::ordered_json reference;
    {
        std::ifstream current(gConfigPath);
        if (current)
            reference = nlohmann::ordered_json::parse(current, nullptr, false);
    }
    const nlohmann::ordered_json ordered = preserveKeyOrder(reference, j);
    std::string tmp = gConfigPath + ".tmp";
    {
        std::ofstream o(tmp, std::ios::trunc);
        if (!o)
            return "не могу открыть " + tmp;
        o << ordered.dump(2) << std::endl;
        o.flush();
        if (!o)
            return "ошибка записи " + tmp;
    }
#ifndef _WIN32
    int fd = open(tmp.c_str(), O_RDONLY);
    if (fd >= 0)
    {
        fsync(fd);
        close(fd);
    }
#endif
    // бэкап предыдущего (один шаг назад); fs::rename заменяет существующий
    // файл и на Windows (rename() из CRT там падает с EEXIST)
    std::error_code error;
    std::filesystem::rename(gConfigPath, gConfigPath + ".bak", error);
    error.clear();
    std::filesystem::rename(tmp, gConfigPath, error);
    if (error)
        return "rename failed: " + error.message();
#ifndef _WIN32
    sync();
#endif
    gOwnSaveMtime = cfgMtime(gConfigPath);
    return "";
}

// Веб-интерфейс управления (:8081):
//   GET  /            — страница: превью (:8080), выбор анализатора, редактор конфига
//   GET  /config      — действующая конфигурация (после «Применить» отличается от файла)
//   GET  /blobs.json  — режим blobs: области кадра и диагностика связанных объектов
//   POST /config      — сохранить config.json (валидация json; применит вахтёр)
//   GET  /mode/<имя>  — быстрое переключение processing_mode
//   GET  /train       — режим обучения нейросети (TrainingService)
static const char kPage[] = R"HTML(<!doctype html><html><head><meta charset="utf-8">
<title>SeeSharp vision</title><style>
body{font-family:sans-serif;background:#111;color:#eee;margin:12px}
.layout{clear:both;display:grid;grid-template-columns:minmax(0,1fr) minmax(300px,38%);gap:16px;align-items:start}
.side{position:sticky;top:8px;max-height:calc(100vh - 16px);overflow:auto}
.actions{position:sticky;bottom:0;background:#111;padding:8px 0;border-top:1px solid #333;z-index:3}
@media(max-width:1000px){.layout{grid-template-columns:1fr}.side{position:static;max-height:none;order:-1}.side .streams{grid-template-columns:1fr 1fr}.side .streams img{max-height:max(120px,55vh)}}
button{margin:2px;padding:6px 12px;background:#333;color:#eee;border:1px solid #555;cursor:pointer}
button:hover{background:#464}
button.act{background:#464;border-color:#7a7}
button.selecting{background:#075b75;border-color:#28b4ff}
textarea{width:100%;height:320px;background:#181818;color:#9e9;font-family:monospace;font-size:12px}
img{max-width:100%;border:1px solid #444}.streams{display:grid;grid-template-columns:1fr;gap:8px}.streams h4{margin:4px}.streams>div{min-width:0}.streams img{box-sizing:border-box;width:auto;height:auto;max-height:max(120px,calc((100vh - 170px)/2))}#st{margin-left:10px;color:#fb0}
.selectFrame{position:relative;display:inline-block;max-width:100%}.selectFrame img{display:block}.selectFrame canvas{position:absolute;inset:0;width:100%;height:100%;cursor:crosshair}
.selectFrame{overflow:hidden}.selectFrame img{cursor:crosshair}
.focusMark{position:absolute;pointer-events:none;transform:translate(-50%,-50%);width:20%;height:20%;box-sizing:border-box;border:2px solid #ffc34d;box-shadow:0 0 0 1px #1119}
.focusMark[data-state=locked]{border-color:#6bf498}.focusMark[data-state=low_contrast]{border-color:#ff8768}
#focusHint,#focusHint1{display:block;color:#bbb;margin:3px 0}
#focusHint[hidden],#focusHint1[hidden],.noVideo #focusHint,.noVideo #focusHint1,.noVideo .focusMark{display:none}
.noVideo img,.noVideo canvas{display:none}.noVideoNote{display:none;padding:18px 8px;border:1px dashed #444;color:#888;font-size:13px}.noVideo .noVideoNote{display:block}
#previewOff{display:none;margin:4px 0 10px;color:#888;font-size:13px}
#sourceSwitch:not([hidden]){display:flex;align-items:center;gap:4px;flex-wrap:wrap}
#sourceSwitch span{margin-right:6px;color:#ccc}
#sourceSwitch button{margin:0;padding:5px 12px;border-radius:4px}
#sourceSwitch [aria-pressed=true]{background:#365b3c;border-color:#8aba89}
#sources{display:grid;grid-template-columns:minmax(0,1fr);gap:8px}
#sources.both{grid-template-columns:repeat(2,minmax(0,1fr))}
.streams.dualView #sources{grid-column:1/-1}
.streams.dualView #vCell{grid-column:1/-1}
#sources>div{min-width:0}
#sourceSwitch{grid-column:1/-1}
.row.classColorRow{flex-wrap:wrap;gap:6px 10px}.row.classColorRow label{flex:initial;display:flex;align-items:center;gap:4px}
.blobSampler{display:flex;flex-wrap:wrap;align-items:center;gap:4px 8px;margin:6px 0 4px}.blobSampler input{width:55px;background:#222;color:#eee;border:1px solid #555;padding:4px}
details{border:1px solid #383838;margin:6px 0;background:#161616}
details>summary{padding:5px 8px;cursor:pointer;background:#1e1e1e;color:#cda;font-weight:bold}
details details>summary{font-weight:normal;color:#9bd}
.body{padding:4px 10px 8px}
.row{display:flex;align-items:center;gap:8px;padding:2px 0}
.row label{flex:0 0 260px;color:#bbb;font-size:13px}.row label .help{cursor:help;border-bottom:1px dotted #666}
.row input[type=text],.row input[type=number]{background:#222;color:#eee;border:1px solid #555;padding:3px 6px;width:190px}
.row select{background:#222;color:#eee;border:1px solid #555;padding:3px 6px;width:204px}
.row input[type=color]{width:38px;height:28px;padding:1px;border:1px solid #555;background:#222;cursor:pointer}
.blobColorRow{flex-wrap:wrap}.blobColorEditor{flex:1 0 100%;display:flex;flex-wrap:wrap;gap:10px;align-items:center;padding:8px;box-sizing:border-box;background:#202020}
.blobColorEditor label{flex:initial;display:flex;align-items:center;gap:4px}.blobColorEditor input[type=number]{width:70px}.blobColorEditor canvas{width:180px;height:180px;touch-action:none;cursor:crosshair}.blobColorEditor select{background:#222;color:#eee;padding:5px}.blobColorBounds{flex-basis:100%;display:grid;gap:6px}.blobColorChannels{display:flex;flex-wrap:wrap;gap:8px}.blobColorEditor .hint{flex-basis:100%;color:#aaa}
.row input:focus{border-color:#7a7;outline:none}
.cameraControls .row{flex-wrap:wrap;padding:5px 0}
.cameraControls .row[hidden]{display:none}
.cameraControls details{margin-top:8px}
.cameraControls .row label{flex:0 0 160px}
.cameraControls .row input[type=number]{width:68px}
.cameraControls input[type=range]{flex:1;min-width:110px;max-width:320px;accent-color:#86c98b}
.cameraControls .hint{color:#bbb;display:block;margin:6px 0}
.hint{color:#666;font-size:12px}
.linkedEditor{border:1px solid #475847;background:#141a14;padding:10px;margin:8px 0}
.linkedEditor h4{margin:4px 0 8px;color:#bdb}.linkedGrid{display:grid;grid-template-columns:repeat(auto-fit,minmax(180px,1fr));gap:6px}
.linkedCard,.linkedRow{border:1px solid #384838;background:#1a211a;padding:7px}.linkedCard select,.linkedRow select{background:#222;color:#eee;border:1px solid #555;padding:4px}
.linkedStatus{border-left:4px solid #777;background:#10140f;padding:6px 9px;margin:6px 0 8px;font-size:13px;line-height:1.5}.linkedStatus.ok{border-color:#3ddc84}.linkedStatus.fail{border-color:#ff5a5a}
.linkedStatus .title{font-weight:bold;color:#eee}.linkedStatus .good{color:#9fd8a8}.linkedStatus .bad{color:#ffa0a0}
.linkedTeach{border:1px dashed #28b4ff;background:#101a20;padding:8px;margin:6px 0}.linkedTeach .row{flex-wrap:wrap;gap:6px 16px}.linkedTeach label{flex:initial}.linkedTeach select{background:#222;color:#eee;border:1px solid #555;padding:4px}
.linkedRow{display:flex;align-items:center;gap:6px;margin-top:5px}.linkedRow span{color:#9bd}.danger{color:#fbb;border-color:#744}
.swatch{display:inline-block;width:16px;height:16px;border:1px solid #888;vertical-align:middle;margin-right:5px}
#devTests{border-collapse:collapse;width:100%;font-size:13px}#devTests td{border-top:1px solid #333;padding:3px 6px;vertical-align:top}
.pass{color:#8d8}.fail{color:#f88}.skip{color:#bb8}
</style></head><body>
<h3 id="appTitle">SeeSharp vision</h3><label><span id="languageLabel">Language</span> <select id="language" onchange="setLanguage(this.value)"><option value="ru">Русский</option><option value="en">English</option></select></label>
<label class="hint"><input type="checkbox" id="devMode"> <span data-ru="Режим разработчика" data-en="Developer mode">Режим разработчика</span></label>
<a id="trainLink" href="/train" style="display:inline-block;margin:4px 0 4px 12px;color:#c9a7ff;border:1px solid #6d4bb0;padding:6px 12px;text-decoration:none">Обучение нейросети →</a>
<div class="layout"><div class="main">
<div id="modes"></div>
<h4><span id="parametersTitle">Параметры</span> <span class="hint" id="parametersHint">(секция активного режима + общие)</span></h4>
<div><label class="hint"><input type="checkbox" id="all" onchange="render()"> <span id="showAllLabel">показать все секции</span></label>
&nbsp;<label class="hint"><input type="checkbox" id="raw" onchange="render()"> <span id="rawLabel">редактировать JSON</span></label></div>
<div id="paramTabs"><button id="detectorTab" class="act" onclick="setParamTab('detector')">Detector parameters</button>
<button id="generalTab" onclick="setParamTab('general')">General parameters</button>
<button id="uartTab" onclick="setParamTab('uart')">UART metadata</button>
<button id="stereoTab" hidden onclick="setParamTab('stereo')" data-ru="Стереозрение" data-en="Stereo vision">Stereo vision</button></div>
)HTML"
#include "web/stereo.hpp"
R"HTML(
<div id="form"></div>
<textarea id="cfg" spellcheck="false" style="display:none"></textarea>
<div class="actions"><button id="applyButton" onclick="send('/apply')">Применить (до перезапуска)</button>
<button id="saveButton" onclick="send('/config')">Сохранить (постоянно)</button>
<button id="revertButton" onclick="revert()">Откатить к сохранённому</button><span id="st"></span></div>
<details id="uartLogPanel"><summary data-ru="Журнал приёма UART" data-en="UART RX log">Журнал приёма UART</summary>
<p data-ru="Приём модуля ← передача контроллера. BYTES — сырые данные; PACKET — команда DXL или двоичное эхо; INFO/WARN/ERROR — события транспорта. Последние 200 записей." data-en="CM5 RX ← controller TX. BYTES: raw data; PACKET: DXL command or binary echo; INFO/WARN/ERROR: transport events. Last 200 entries.">Приём модуля ← передача контроллера. BYTES — сырые данные; PACKET — команда DXL или двоичное эхо; INFO/WARN/ERROR — события транспорта. Последние 200 записей.</p>
<button id="uartLogPause" data-ru="Пауза" data-en="Pause">Пауза</button>
<label><input id="uartLogRaw" type="checkbox"><span data-ru="Показать байты" data-en="Show raw bytes">Показать байты</span></label>
<div id="uartLogStatus" role="status" data-ru="Откройте журнал для загрузки" data-en="Open the log to load it">Откройте журнал для загрузки</div>
<pre id="uartLogOutput" style="max-height:360px;overflow:auto;white-space:pre-wrap;overflow-wrap:anywhere"></pre>
</details>
<details id="uartTxLogPanel"><summary data-ru="Журнал передачи UART" data-en="UART TX log">Журнал передачи UART</summary>
<p data-ru="Передача UART → приём контроллера. BYTES — записанные данные; PACKET — ответ DXL или двоичный кадр; INFO/WARN/ERROR — события транспорта. Последние 200 записей." data-en="UART TX → controller RX. BYTES: written data; PACKET: DXL response or binary frame; INFO/WARN/ERROR: transport events. Last 200 entries.">Передача UART → приём контроллера. BYTES — записанные данные; PACKET — ответ DXL или двоичный кадр; INFO/WARN/ERROR — события транспорта. Последние 200 записей.</p>
<button id="uartTxLogPause" data-ru="Пауза" data-en="Pause">Пауза</button>
<label><input id="uartTxLogRaw" type="checkbox"><span data-ru="Показать байты" data-en="Show raw bytes">Показать байты</span></label>
<div id="uartTxLogStatus" role="status" data-ru="Откройте журнал для загрузки" data-en="Open the log to load it">Откройте журнал для загрузки</div>
<pre id="uartTxLogOutput" style="max-height:360px;overflow:auto;white-space:pre-wrap;overflow-wrap:anywhere"></pre>
</details>
<details id="devPanel" open hidden><summary data-ru="Режим разработчика: самотесты" data-en="Developer mode: self-tests">Режим разработчика: самотесты</summary><div class="body">
<p class="hint" data-ru="Тесты выполняются внутри mainCV на устройстве. unit — код протоколов; live — работающая программа (HTTP-маршруты, порт UART, передача); hardware — посылает байты в UART (перемычка TX↔RX). На платах нужен токен администратора (ниже)." data-en="Tests run inside mainCV on the device. unit — pure protocol code; live — the running program (HTTP routes, UART port, TX); hardware — sends bytes to UART (TX↔RX jumper). On boards the admin token below is required.">Тесты выполняются внутри mainCV на устройстве. unit — код протоколов; live — работающая программа (HTTP-маршруты, порт UART, передача); hardware — посылает байты в UART (перемычка TX↔RX). На платах нужен токен администратора (ниже).</p>
<label><input type="checkbox" id="devHardware"> <span data-ru="Разрешить аппаратные тесты" data-en="Allow hardware tests">Разрешить аппаратные тесты</span></label>
<div><button id="devRunAll" data-ru="Запустить все" data-en="Run all">Запустить все</button><button id="devRunSelected" data-ru="Запустить выбранные" data-en="Run selected">Запустить выбранные</button><button id="devReload" data-ru="Обновить список" data-en="Reload list">Обновить список</button></div>
<div id="devStatus" role="status"></div>
<table id="devTests"></table>
</div></details>
<details id="adminPanel"><summary id="adminTitle">System administration</summary><div class="body">
<div class="row"><label data-ru="Токен администратора" data-en="Admin token">Токен администратора</label><input id="admToken" type="password"></div>
<button onclick="adminGet('status')" data-ru="Состояние системы" data-en="System status">Состояние системы</button>
<button onclick="adminGet('processes')" data-ru="Процессы" data-en="Processes">Процессы</button>
<button onclick="adminGet('network')" data-ru="Сеть" data-en="Network">Сеть</button>
<button onclick="adminPost({op:'files',path:document.getElementById('admPath').value})" data-ru="Файлы" data-en="Files">Файлы</button>
<div class="row"><label data-ru="Путь внутри file_root" data-en="Path under file_root">Путь внутри file_root</label><input id="admPath" type="text" value="."></div>
<button onclick="adminPost({op:'read_file',path:admPath.value})" data-ru="Прочитать файл" data-en="Read file">Прочитать файл</button>
<button onclick="adminPost({op:'write_file',path:admPath.value,content:admOut.value})" data-ru="Записать вывод в файл" data-en="Write output to file">Записать вывод в файл</button>
<div class="row"><label>PID</label><input id="admPid" type="number" min="2"></div>
<button onclick="adminPost({op:'process',pid:Number(admPid.value),action:'stop'})" data-ru="Остановить" data-en="Stop">Остановить</button>
<button onclick="adminPost({op:'process',pid:Number(admPid.value),action:'kill'})" data-ru="Завершить принудительно" data-en="Kill">Завершить принудительно</button>
<button onclick="adminPost({op:'process',pid:Number(admPid.value),action:'pause'})" data-ru="Приостановить" data-en="Pause">Приостановить</button>
<button onclick="adminPost({op:'process',pid:Number(admPid.value),action:'resume'})" data-ru="Возобновить" data-en="Resume">Возобновить</button>
<div class="row"><label data-ru="Сетевой запрос (JSON)" data-en="Network request JSON">Сетевой запрос (JSON)</label><input id="admNet" type="text" value='{"op":"network","connection":"wlan0","mode":"dhcp"}'></div>
<button onclick="adminNetwork()" data-ru="Применить сетевую конфигурацию" data-en="Apply network configuration">Применить сетевую конфигурацию</button>
<div class="row"><label data-ru="Команда терминала" data-en="Terminal command">Команда терминала</label><input id="admCmd" type="text"></div>
<button id="admRun" onclick="adminPost({op:'terminal',command:document.getElementById('admCmd').value})" data-ru="Выполнить" data-en="Execute">Выполнить</button>
<span class="hint" id="admTerminalOff" hidden data-ru="Терминал выключен: включите system_admin.terminal_enabled в конфигурации." data-en="The terminal is disabled: enable system_admin.terminal_enabled in the configuration.">Терминал выключен: включите system_admin.terminal_enabled в конфигурации.</span>
<textarea id="admOut" spellcheck="false"></textarea>
</div></details>
</div>
<aside class="side">
<div id="previewOff">Web preview is disabled</div>
<div class="streams" id="streams">
<div id="sourceSwitch" role="group" aria-labelledby="sourceSwitchLabel" hidden>
<span id="sourceSwitchLabel">Camera</span>
<button type="button" data-source="0" aria-pressed="true">0</button>
<button type="button" data-source="1" aria-pressed="false">1</button>
<button type="button" data-source="both" aria-pressed="false" id="showBoth">Both</button>
</div>
<div id="sources"><div id="srcCell" class="noVideo"><h4 id="sourceTitle">Source</h4><div class="selectFrame"><img id="src" alt=""><canvas id="selection"></canvas></div><div class="noVideoNote">No video</div>
<span class="hint" id="focusHint" hidden></span>
<div class="blobSampler" id="blobSampler"><span id="blobPatternLabel">Blob pattern index</span><input id="blobPattern" type="number" min="0" value="0">
<button id="configureBlobButton" onclick="configureBlobFromSelection()">Configure blob from selected contour</button>
<span class="hint" id="blobSelectionHint">Hold the pointer and trace the object contour</span></div></div>
<div id="src1Cell" class="noVideo" hidden><h4 id="source1Title">Source 1</h4><div class="selectFrame"><img id="src1" alt="" draggable="false"></div><div class="noVideoNote">No video</div><span class="hint" id="focusHint1" hidden></span></div></div>
<div id="vCell" class="noVideo"><h4 id="resultTitle">Detection result</h4><img id="v" alt=""><div class="noVideoNote">No video</div></div></div>
</aside></div>
<script>
)HTML"
#include "web/dev_mode_js.hpp"
R"HTML(
setupDevMode();
</script>
<script>
// Keep UART diagnostics independent of video, canvas and configuration setup.
function setupUartLog(prefix,direction){
  const panel=document.getElementById(prefix+'Panel');
  const status=document.getElementById(prefix+'Status');
  const out=document.getElementById(prefix+'Output');
  const pause=document.getElementById(prefix+'Pause');
  const raw=document.getElementById(prefix+'Raw');
  let paused=false,busy=false,timer=null,lastLog=null;
  function renderLog(log){
    delete status.dataset.ru;delete status.dataset.en;status.textContent=uartLogSummary(log,direction);
    const atBottom=out.scrollHeight-out.scrollTop-out.clientHeight<30;
    out.textContent=log.entries.filter(e=>uartEntryVisible(e,raw.checked)).map(uartEntryText).join('\n')||
      (direction==='TX'?ui2('Нет переданных пакетов','No transmitted packets'):ui2('Нет принятых пакетов','No received packets'));
    if(atBottom)out.scrollTop=out.scrollHeight;
  }
  async function poll(){
    if(busy)return;
    clearTimeout(timer);
    if(!panel.open||paused)return;
    busy=true;
    if(!lastLog)setUiText(status,'Загрузка журнала UART '+direction+'…','Loading the UART '+direction+' log…');
    const controller=new AbortController();
    const timeout=setTimeout(()=>controller.abort(),5000);
    try{
      const response=await fetch('/uart/'+direction.toLowerCase()+'-log',{cache:'no-store',signal:controller.signal});
      if(!response.ok)throw new Error('HTTP '+response.status);
      const log=await response.json();
      if(!Array.isArray(log.entries))throw new Error('Invalid UART log response');
      lastLog=log;
      if(!paused)renderLog(log);
    }catch(error){
      const reason=error.name==='AbortError'?null:error.message;setUiText(status,'UART '+direction+': '+(reason||'сервер не ответил за 5 секунд'),'UART '+direction+': '+(reason||'request timed out after 5 seconds'));
    }finally{
      clearTimeout(timeout);
      busy=false;
      if(panel.open&&!paused)timer=setTimeout(poll,1000);
    }
  }
  panel.addEventListener('toggle',poll);
  pause.addEventListener('click',()=>{
    paused=!paused;
    setUiText(pause,paused?'Продолжить':'Пауза',paused?'Resume':'Pause');
    if(paused)clearTimeout(timer);else poll();
  });
  raw.addEventListener('change',()=>{if(lastLog)renderLog(lastLog);});
  poll();
}
setupUartLog('uartLog','RX');
setupUartLog('uartTxLog','TX');
</script>
<script>
const modes=['off','aruco_detection','object_detection','classification','blob_detection','line_detection','circle_detection'];
let language='ru',languageChosen=false;
const uiText={
  ru:{language:'Язык',source:'Исходное видео',result:'Результат детекции',blobPattern:'Номер цветового шаблона',configureBlob:'Настроить blob по выделенному контуру',selectHint:'Удерживая кнопку, обведите контур объекта',parameters:'Параметры',parametersHint:'(активный алгоритм и общие настройки)',showAll:'показать все разделы',raw:'редактировать JSON',detectorTab:'Параметры детектора',generalTab:'Общие параметры',uartTab:'Метаданные UART',apply:'Применить',save:'Сохранить',revert:'Откатить',linkedEditor:'Редактор связанного объекта',components:'Количество blobs в связанном объекте',selectVideo:'Выбрать на видео',remove:'Удалить',drawLink:'Провести связь на видео',manualLink:'Добавить связь вручную',base:'базовый',baseLink:'Базовая связь',admin:'Системное администрирование',configureBlobHint:'Пересчитывает цветовой диапазон, площадь и минимальные размеры шаблона с указанным номером по пикселям внутри обведённого контура. Положение на кадре не запоминает.',selectVideoHint:'То же, что «Настроить blob по выделенному контуру» для шаблона, назначенного этому компоненту, и дополнительно запоминает положение компонента на кадре для построения связей. Оба действия перезаписывают один и тот же цветовой шаблон: действует последнее.',train:'Обучение нейросети →'},
  en:{language:'Language',source:'Source video',result:'Detection result',blobPattern:'Blob pattern index',configureBlob:'Configure blob from selected contour',selectHint:'Hold the pointer and trace the object contour',parameters:'Parameters',parametersHint:'(active detector and general settings)',showAll:'show all sections',raw:'edit JSON',detectorTab:'Detector parameters',generalTab:'General parameters',uartTab:'UART metadata',apply:'Apply',save:'Save',revert:'Revert',linkedEditor:'Linked blob object editor',components:'Number of blobs in linked object',selectVideo:'Select on video',remove:'Remove',drawLink:'Draw link on video',manualLink:'Add link manually',base:'base',baseLink:'Base link',admin:'System administration',configureBlobHint:'Recomputes the color range, area and minimum size of the pattern with the given index from the pixels inside the traced contour. Does not remember the position on the frame.',selectVideoHint:'Same as "Configure blob from selected contour" for the pattern assigned to this component, and additionally remembers the component position on the frame for links. Both actions overwrite the same color pattern: the last one wins.',train:'Model training →'}
};
const modeNames={ru:{off:'Выключено',aruco_detection:'ArUco-маркеры',object_detection:'Объекты YOLO',classification:'Классификация',blob_detection:'Цветовые blobs',line_detection:'Линии',circle_detection:'Окружности'},en:{off:'Off',aruco_detection:'ArUco detection',object_detection:'Object detection',classification:'Classification',blob_detection:'Blob detection',line_detection:'Line detection',circle_detection:'Circle detection'}};
function tr(key){return (uiText[language]||uiText.en)[key]||key;}
function applyLocalization(){
  const values={languageLabel:tr('language'),sourceTitle:tr('source'),resultTitle:tr('result'),blobPatternLabel:tr('blobPattern'),configureBlobButton:tr('configureBlob'),blobSelectionHint:tr('selectHint'),parametersTitle:tr('parameters'),parametersHint:tr('parametersHint'),showAllLabel:tr('showAll'),rawLabel:tr('raw'),detectorTab:tr('detectorTab'),generalTab:tr('generalTab'),uartTab:tr('uartTab'),applyButton:tr('apply'),saveButton:tr('save'),revertButton:tr('revert'),adminTitle:tr('admin'),trainLink:tr('train')};
  Object.entries(values).forEach(([id,value])=>{const element=document.getElementById(id);if(element)element.textContent=value;});
  document.getElementById('configureBlobButton').title=tr('configureBlobHint');
  document.querySelectorAll('.noVideoNote').forEach(note=>note.textContent=t2('Нет видео: кадры не поступают','No video: no frames received'));
  document.getElementById('previewOff').textContent=t2('Веб-просмотр выключен (web_preview.enabled в общих параметрах).','Web preview is disabled (web_preview.enabled in general parameters).');
  document.getElementById('language').value=language;
  seesharpLanguage=language;document.documentElement.lang=language;localizeStatic();
  if(platformBoard==='mtv3'){
    document.getElementById('sourceSwitchLabel').textContent=t2('Камера','Camera');
    document.getElementById('showBoth').textContent=t2('Обе','Both');
    document.getElementById('sourceTitle').textContent=tr('source')+' 0';
    document.getElementById('source1Title').textContent=tr('source')+' 1';
    document.getElementById('resultTitle').textContent=tr('result')+' · '+t2('Камера 0','Camera 0');
  }
  [...document.getElementById('modes').children].forEach(button=>button.textContent=(modeNames[language]||modeNames.en)[button.dataset.m]||button.dataset.m);
}
function setLanguage(value){
  if(Object.keys(cfgObj).length)cfgObj=collect();language=value==='en'?'en':'ru';languageChosen=true;
  cfgObj.general_params=cfgObj.general_params||{};cfgObj.general_params.ui_language=language;applyLocalization();render();
}
// Пока кадров нет (камера молчит или просмотр выключен), области видео не
// показываются и не принимают указатель.
let streamsOn=true,sourceView='0';
const sourceSwitch=document.getElementById('sourceSwitch');
const streamRetries={};
function setVideoState(id,ready){
  document.getElementById(id+'Cell').classList.toggle('noVideo',!ready);
  if(id!=='src')return;
  document.getElementById('configureBlobButton').disabled=!ready;
  if(ready)resizeSelectionOverlay();else{selectionStart=null;selectionPolygon=null;}
}
function startVideoStream(id,path){
  const image=document.getElementById(id);
  if(image.hasAttribute('src'))return;
  image.onload=()=>setVideoState(id,image.naturalWidth>0);
  image.onerror=()=>{setVideoState(id,false);clearTimeout(streamRetries[id]);
    streamRetries[id]=setTimeout(()=>{if(streamsOn&&image.onerror)image.src=path+'?t='+Date.now();},1000);};
  image.src=path+'?t='+Date.now();
}
function stopVideoStream(id){
  clearTimeout(streamRetries[id]);
  const image=document.getElementById(id);
  image.onload=null;image.onerror=null;image.removeAttribute('src');setVideoState(id,false);
}
function selectSource(view){
  sourceView=view;
  for(const button of sourceSwitch.querySelectorAll('button'))
    button.setAttribute('aria-pressed',String(button.dataset.source===view));
  document.getElementById('sources').classList.toggle('both',view==='both');
  document.getElementById('streams').classList.toggle('dualView',view==='both');
  document.getElementById('srcCell').hidden=view==='1';
  document.getElementById('src1Cell').hidden=view==='0';
  if(streamsOn&&view!=='1')startVideoStream('src','/source.mjpg');else stopVideoStream('src');
  if(streamsOn&&view!=='0')startVideoStream('src1','/source1.mjpg');else stopVideoStream('src1');
  if(view!=='1')requestAnimationFrame(resizeSelectionOverlay);
}
for(const button of sourceSwitch.querySelectorAll('button'))
  button.onclick=()=>selectSource(button.dataset.source);
function updateStreams(){
  const enabled=(cfgObj.web_preview||{}).enabled!==false;
  document.getElementById('streams').style.display=enabled?'':'none';
  document.getElementById('previewOff').style.display=enabled?'none':'block';
  if(!enabled)document.getElementById('blobSampler').style.display='none';
  if(enabled===streamsOn)return;
  streamsOn=enabled;
  selectSource(sourceView);
  if(enabled)startVideoStream('v','/preview.mjpg');else stopVideoStream('v');
}
window.addEventListener('resize',resizeSelectionOverlay);
const selectionCanvas=document.getElementById('selection'),selectionContext=selectionCanvas.getContext('2d');
let selectionStart=null,selectionPolygon=null,linkedAction=null;
document.getElementById('configureBlobButton').disabled=true;
startVideoStream('src','/source.mjpg');
startVideoStream('v','/preview.mjpg');
function resizeSelectionOverlay(){
  const image=document.getElementById('src'),rect=image.getBoundingClientRect();
  selectionCanvas.width=Math.max(1,Math.round(rect.width));selectionCanvas.height=Math.max(1,Math.round(rect.height));drawSelection();
}
function selectionPoint(event){const rect=selectionCanvas.getBoundingClientRect();return{x:(event.clientX-rect.left)*selectionCanvas.width/rect.width,y:(event.clientY-rect.top)*selectionCanvas.height/rect.height};}
function drawSelection(){selectionContext.clearRect(0,0,selectionCanvas.width,selectionCanvas.height);
  if(cur!=='blob_detection')return;   // контур, компоненты и связи относятся только к режиму blobs
  drawLinkedOverlay();   // области кадра, выбранные части и диагностика связанных объектов
  if(selectionPolygon&&selectionPolygon.length){selectionContext.fillStyle='rgba(40,180,255,.18)';selectionContext.strokeStyle='#28b4ff';selectionContext.lineWidth=2;
    selectionContext.beginPath();selectionContext.moveTo(selectionPolygon[0].x,selectionPolygon[0].y);selectionPolygon.slice(1).forEach(point=>selectionContext.lineTo(point.x,point.y));
    if(!selectionStart&&selectionPolygon.length>=3)selectionContext.closePath();selectionContext.fill();selectionContext.stroke();}}
selectionCanvas.onpointerdown=event=>{if(linkedAction&&linkedAction.type==='teach'){pickLinkedBlob(selectionPoint(event));return;}
  selectionStart=selectionPoint(event);selectionCanvas.setPointerCapture(event.pointerId);selectionPolygon=[selectionStart];};
selectionCanvas.onpointermove=event=>{if(!selectionStart)return;const point=selectionPoint(event);
  if(!selectionPolygon.length||Math.hypot(point.x-selectionPolygon[selectionPolygon.length-1].x,point.y-selectionPolygon[selectionPolygon.length-1].y)>=3)selectionPolygon.push(point);drawSelection();};
selectionCanvas.onpointerup=event=>{if(!selectionStart)return;selectionStart=null;
  if(selectionPolygon&&selectionPolygon.length<3)selectionPolygon=null;drawSelection();
  if(linkedAction&&linkedAction.type==='part')assignLinkedPartFromSelection(linkedAction.patternIndex,linkedAction.nodeIndex);};
function percentile(values,fraction){values.sort((a,b)=>a-b);return values[Math.min(values.length-1,Math.floor(values.length*fraction))];}
function pointInPolygon(x,y,polygon){let inside=false;for(let i=0,j=polygon.length-1;i<polygon.length;j=i++){
  const a=polygon[i],b=polygon[j];if(((a.y>y)!==(b.y>y))&&(x<(b.x-a.x)*(y-a.y)/(b.y-a.y)+a.x))inside=!inside;}return inside;}
function polygonArea(polygon){let area=0;for(let i=0,j=polygon.length-1;i<polygon.length;j=i++)area+=polygon[j].x*polygon[i].y-polygon[i].x*polygon[j].y;return Math.abs(area)*.5;}
function polygonCenter(polygon){return{x:polygon.reduce((sum,p)=>sum+p.x,0)/polygon.length,y:polygon.reduce((sum,p)=>sum+p.y,0)/polygon.length};}
function configureBlobFromSelection(){
  const currentConfig=current();if(!currentConfig)return;cfgObj=currentConfig;
  const image=document.getElementById('src'),patterns=((cfgObj.blob_detection||{}).one_color_patterns||[]);
  const index=Number(document.getElementById('blobPattern').value);
  if(!selectionPolygon||selectionPolygon.length<3){st.textContent=t2('Сначала обведите замкнутый контур вокруг объекта.','Trace a closed contour around the blob first.');return;}
  if(!image.naturalWidth||!image.naturalHeight){st.textContent=t2('Исходный кадр ещё не готов.','Source frame is not ready.');return;}
  if(!Number.isInteger(index)||index<0||index>=patterns.length){st.textContent=t2('Номер цветового шаблона вне диапазона.','Blob pattern index is out of range.');return;}
  const scaleX=image.naturalWidth/selectionCanvas.width,scaleY=image.naturalHeight/selectionCanvas.height;
  const polygon=selectionPolygon.map(point=>({x:point.x*scaleX,y:point.y*scaleY}));
  const xs=polygon.map(point=>point.x),ys=polygon.map(point=>point.y);
  const roi={x:Math.max(0,Math.floor(Math.min(...xs))),y:Math.max(0,Math.floor(Math.min(...ys))),
    w:Math.max(1,Math.ceil(Math.max(...xs))-Math.floor(Math.min(...xs))),h:Math.max(1,Math.ceil(Math.max(...ys))-Math.floor(Math.min(...ys)))};
  roi.w=Math.min(roi.w,image.naturalWidth-roi.x);roi.h=Math.min(roi.h,image.naturalHeight-roi.y);
  const sample=document.createElement('canvas');sample.width=image.naturalWidth;sample.height=image.naturalHeight;
  const context=sample.getContext('2d',{willReadFrequently:true});context.drawImage(image,0,0);
  const pixels=context.getImageData(roi.x,roi.y,roi.w,roi.h).data,samples=[];
  const stride=Math.max(1,Math.floor((roi.w*roi.h)/12000));
  for(let pixel=0;pixel<roi.w*roi.h;pixel+=stride){const x=pixel%roi.w,row=Math.floor(pixel/roi.w);if(!pointInPolygon(roi.x+x+.5,roi.y+row+.5,polygon))continue;
    const offset=pixel*4,r=pixels[offset],g=pixels[offset+1],b=pixels[offset+2],y=.299*r+.587*g+.114*b;samples.push([y,(r-y)*.713+128,(b-y)*.564+128,r,g,b]);}
  if(samples.length<10){st.textContent=t2('Выделенный контур слишком мал.','Selected contour is too small.');return;}
  const center=[0,1,2].map(channel=>percentile(samples.map(sample=>sample[channel]),.5));
  let foreground=samples.filter(sample=>Math.hypot(sample[1]-center[1],sample[2]-center[2])<=24&&Math.abs(sample[0]-center[0])<=55);
  if(foreground.length<samples.length*.1)foreground=samples.sort((a,b)=>Math.hypot(a[0]-center[0],a[1]-center[1],a[2]-center[2])-Math.hypot(b[0]-center[0],b[1]-center[1],b[2]-center[2])).slice(0,Math.max(1,Math.floor(samples.length*.5)));
  const pattern=patterns[index],area=polygonArea(polygon)*foreground.length/samples.length;
  normalizeBlobColor(pattern);
  const modelSamples=foreground.map(sample=>colorRgbToModel(sample.slice(3),pattern.color_model));
  const maxima=colorModelMaxima(pattern.color_model);
  pattern.lower_range=maxima.map((max,i)=>Math.max(0,percentile(modelSamples.map(v=>v[i]),.05)-max*.025));
  pattern.upper_range=maxima.map((max,i)=>Math.min(max,percentile(modelSamples.map(v=>v[i]),.95)+max*.025));
  if(colorHasHue(pattern.color_model)){
    const hues=modelSamples.map(v=>v[0]),anchor=hues[0];
    const unwrapped=hues.map(h=>anchor+((h-anchor+540)%360)-180);
    const lo=percentile(unwrapped,.05)-9,hi=percentile(unwrapped,.95)+9;
    pattern.lower_range[0]=hi-lo>=360?0:(lo+360)%360;
    pattern.upper_range[0]=hi-lo>=360?360:(hi+360)%360;
  }
  pattern.min_area=Math.max(1,Math.round(area*.45));pattern.max_area=Math.round(area*1.9);
  pattern.min_width=Math.max(1,Math.round(roi.w*.5));pattern.min_height=Math.max(1,Math.round(roi.h*.5));
  st.textContent=t2('Шаблон '+index+' настроен по контуру '+Math.round(polygonArea(polygon))+' пикс². Проверьте параметры и нажмите «Применить».','Blob pattern '+index+' configured from a '+Math.round(polygonArea(polygon))+' px² contour. Review and Apply settings.');
  render();
}
const md=document.getElementById('modes');
let cur='', cfgObj={}, paramTab='detector';
modes.forEach(m=>{const b=document.createElement('button');b.textContent=(modeNames[language]||modeNames.en)[m]||m;b.dataset.m=m;
b.onclick=()=>{st.textContent=language==='ru'?'Запуск режима…':'Starting mode…';fetch('/mode/'+m).then(r=>r.text()).then(t=>{st.textContent=serverText(t);if(t.startsWith('mode='))load();}).catch(error=>{st.textContent=(language==='ru'?'Ошибка переключения режима: ':'Mode switch failed: ')+error.message;});};
md.appendChild(b);});
function mark(){[...md.children].forEach(b=>b.className=b.dataset.m===cur?'act':'');const blobMode=cur==='blob_detection';document.getElementById('blobSampler').style.display=blobMode?'flex':'none';
  // Вне режима blobs разметка на исходном видео не рисуется и не принимает указатель;
  // назначенные компоненты сохраняются и появятся снова при возврате в режим.
  selectionCanvas.style.pointerEvents=blobMode?'':'none';if(!blobMode){selectionStart=null;selectionPolygon=null;linkedAction=null;}
  updateStreams();drawSelection();}
function setParamTab(tab){
  if(tab==='stereo' || paramTab==='stereo'){
    if(document.getElementById('raw').checked)cfgObj=JSON.parse(document.getElementById('cfg').value);
    else cfgObj=collect();
    document.getElementById('raw').checked=false;
    document.getElementById('raw').parentElement.hidden=tab==='stereo';
    document.getElementById('stereoTab').className=tab==='stereo'?'act':'';
    document.getElementById('stereoPanel').hidden=tab!=='stereo';
    document.getElementById('applyButton').parentElement.hidden=tab==='stereo';
    if(tab==='stereo')stereo.open();
  }
  paramTab=tab;
  document.getElementById('detectorTab').className=tab==='detector'?'act':'';
  document.getElementById('generalTab').className=tab==='general'?'act':'';
  document.getElementById('uartTab').className=tab==='uart'?'act':'';
  document.getElementById('all').parentElement.style.display=tab==='detector'?'':'none';
  render();
}
function el(t,c){const e=document.createElement(t);if(c)e.className=c;return e;}
const labels={
min_radius:'Minimum radius, px',max_radius:'Maximum radius, px',distance:'Minimum center distance, px',
hough_param1:'Edge threshold',hough_param2:'Accumulator threshold',min_area:'Minimum area, px²',max_area:'Maximum area, px²',
min_width:'Minimum width, px',min_height:'Minimum height, px',min_circularity:'Minimum circularity, 0–1',max_circularity:'Maximum circularity, 0–1',
min_inertia:'Minimum inertia, 0–1',max_inertia:'Maximum inertia, 0–1',min_convexity:'Minimum convexity, 0–1',max_convexity:'Maximum convexity, 0–1',
min_vertices:'Minimum vertices',max_vertices:'Maximum vertices',polygon_approximation:'Polygon approximation, contour fraction',
lower_range:'Lower YCrCb range [Y, Cr, Cb]',upper_range:'Upper YCrCb range [Y, Cr, Cb]',min_luminance:'Minimum luminance Y, 0–255',max_luminance:'Maximum luminance Y, 0–255',
min_chrominance_red:'Minimum chrominance Cr, 0–255',max_chrominance_red:'Maximum chrominance Cr, 0–255',min_chrominance_blue:'Minimum chrominance Cb, 0–255',max_chrominance_blue:'Maximum chrominance Cb, 0–255',
enable_one_color_detection:'Enable single-color detection',enable_multicolor_detection:'Enable composite-color detection',max_composite_objects:'Maximum composite objects',
canny_threshold1:'Canny lower threshold',canny_threshold2:'Canny upper threshold',canny_aperture_size:'Canny aperture size, px',canny_l2_gradient:'Use precise L2 gradient',
hough_rho:'Hough distance resolution, px',hough_theta:'Hough angle resolution, rad',hough_threshold:'Hough vote threshold',hough_min_line_length:'Minimum line length, px',hough_max_line_gap:'Maximum line gap, px',
min_angle:'Minimum angle, deg',max_angle:'Maximum angle, deg',max_lines:'Maximum detected lines',roi_x:'ROI X, frame fraction',roi_y:'ROI Y, frame fraction',roi_width:'ROI width, frame fraction',roi_height:'ROI height, frame fraction',
dictionary:'ArUco dictionary',marker_length:'Marker side length, m',allowed_ids:'Allowed marker IDs',confidence_threshold:'Confidence threshold, 0–1',nms_threshold:'NMS IoU threshold, 0–1',max_objects:'Maximum detected objects',
input_width:'Neural network input width, px',input_height:'Neural network input height, px',model_onnx:'ONNX model path',class_names_file:'Class names file',camera_rotation:'Camera rotation, deg',exposure_ev:'Exposure compensation, EV',
white_balance_bgr:'White balance gains [B, G, R]',contrast:'Contrast multiplier',brightness:'Brightness offset',processing_mode:'Processing mode',debug_mode:'Enable debug mode',max_fps:'Maximum frame rate, FPS',
jpeg_quality:'JPEG quality, 0–100',packet_size:'UDP packet size, bytes',port:'Network port',baud:'UART baud rate, bit/s',push_interval_ms:'Push interval, ms',image_size:'Training image size, px',epochs:'Training epochs',
device:'UART device',rs485:'Use RS-485 direction control',startup_push:'Send metadata automatically',eeprom_file:'DXL EEPROM state file',
threshold:'Score threshold, 0–1',overall_threshold:'Overall score threshold, 0–1',weight:'Criterion weight, 0–255',goal:'Target value',angle:'Angle, deg',angle_absolute:'Absolute angle, deg',angle_relative:'Relative angle, deg',length_absolute:'Absolute length, px',length_relative:'Relative length ratio'
};
const hints={
min_radius:'Smallest circle radius accepted by the detector, in pixels.',max_radius:'Largest circle radius accepted by the detector, in pixels.',distance:'Minimum distance between centers of two detected circles, in pixels.',
hough_param1:'Upper edge threshold used internally by the Hough circle detector.',hough_param2:'Circle-center accumulator threshold. Lower values detect more circles and more false positives.',
min_area:'Reject regions whose contour area is smaller than this value.',max_area:'Reject regions whose contour area is larger than this value.',min_width:'Minimum accepted bounding-box width.',min_height:'Minimum accepted bounding-box height.',
min_circularity:'Minimum contour circularity: 1 is a perfect circle and 0 is highly irregular.',max_circularity:'Maximum accepted contour circularity.',min_inertia:'Minimum inertia ratio; values near 1 describe round shapes and values near 0 elongated shapes.',max_inertia:'Maximum accepted inertia ratio.',
min_convexity:'Minimum contour area divided by convex-hull area.',max_convexity:'Maximum contour area divided by convex-hull area.',min_vertices:'Minimum number of vertices after polygon approximation; 0 disables this limit.',max_vertices:'Maximum number of vertices after polygon approximation; 0 disables this limit.',polygon_approximation:'Approximation accuracy relative to contour perimeter. Smaller values preserve more vertices.',
lower_range:'Inclusive lower color threshold in YCrCb channel order: luminance, red chrominance, blue chrominance.',upper_range:'Inclusive upper color threshold in YCrCb channel order.',min_luminance:'Minimum accepted brightness in the Y channel.',max_luminance:'Maximum accepted brightness in the Y channel.',min_chrominance_red:'Minimum accepted Cr channel value.',max_chrominance_red:'Maximum accepted Cr channel value.',min_chrominance_blue:'Minimum accepted Cb channel value.',max_chrominance_blue:'Maximum accepted Cb channel value.',
enable_one_color_detection:'Enables detection and reporting of individual color regions.',enable_multicolor_detection:'Enables matching of composite objects formed by linked color regions.',max_composite_objects:'Maximum number of composite objects reported in one frame.',one_color_patterns:'Definitions of individual YCrCb color patterns.',multicolor_patterns:'Definitions of composite objects and spatial links between their parts.',blob_id:'IDs of color patterns allowed for this composite-object node.',
canny_threshold1:'Lower hysteresis threshold for the Canny edge detector.',canny_threshold2:'Upper hysteresis threshold for the Canny edge detector.',canny_aperture_size:'Sobel kernel size used by Canny; normally 3, 5, or 7.',canny_l2_gradient:'Uses the more accurate Euclidean gradient magnitude when enabled.',
hough_rho:'Distance resolution of the Hough line accumulator.',hough_theta:'Angular resolution of the Hough line accumulator in radians.',hough_threshold:'Minimum accumulator votes required to accept a line.',hough_min_line_length:'Reject line segments shorter than this length.',hough_max_line_gap:'Maximum gap between collinear segments that may be joined.',min_angle:'Smallest accepted line orientation in degrees.',max_angle:'Largest accepted line orientation in degrees.',max_lines:'Maximum number of line segments returned per frame.',
roi_x:'Horizontal start of the processing region, normalized to frame width from 0 to 1.',roi_y:'Vertical start of the processing region, normalized to frame height from 0 to 1.',roi_width:'Processing-region width as a fraction of frame width.',roi_height:'Processing-region height as a fraction of frame height.',
dictionary:'Predefined ArUco dictionary used to decode markers; it must match the printed markers.',marker_length:'Physical marker side length used for pose estimation, in meters.',allowed_ids:'Optional marker ID allowlist. An empty list accepts every ID.',
model_onnx:'Path to the YOLO ONNX model, relative to the application working directory or absolute.',class_names_file:'Text file containing one class name per line in model class order.',class_names:'Inline class-name list used when no external names are supplied.',input_width:'Width to which the neural-network input is letterboxed.',input_height:'Height to which the neural-network input is letterboxed.',confidence_threshold:'Minimum class confidence required before non-maximum suppression.',nms_threshold:'Intersection-over-union threshold used to suppress overlapping boxes.',max_objects:'How many YOLO boxes are kept per frame after non-maximum suppression (NMS); the most confident ones stay. Limits both the result image and the metadata (UDP, USB, UART). Allowed range 1–100: a larger value is reduced to 100.',
processing_mode:'Selects the active image-processing algorithm.',camera_rotation:'Clockwise rotation applied to captured frames; use 0, 90, 180, or 270 degrees.',exposure_ev:'Exposure compensation in exposure-value stops; positive values brighten the image.',white_balance_bgr:'Per-channel gain multipliers applied in blue, green, red order.',contrast:'Pixel contrast multiplier; 1 leaves contrast unchanged.',brightness:'Brightness offset added to pixel channels.',debug_mode:'Enables additional diagnostic output and debug behavior.',
enabled:'Enables this pattern, transport, or subsystem. A disabled color pattern is ignored by single-color and composite blob detection.',host:'Destination host name or IP address.',port:'UDP or TCP destination/listening port.',jpeg_quality:'JPEG encoding quality; larger values improve quality and increase traffic.',packet_size:'Maximum UDP datagram payload size.',max_fps:'Maximum video frames transmitted each second.',device:'Linux device path used by this transport.',metadata:'Enables metadata records on this transport.',video:'Enables encoded video frames on this transport.',
baud:'UART line speed; both ends must use the same value.',uart_binary:'Lightweight binary UART transport used to send detection metadata.',
token:'Token required by privileged web-administration endpoints.',file_root:'Filesystem root exposed by the web file manager.',terminal_enabled:'Allows execution of terminal commands through the administration API.',
data_yaml:'YOLO dataset description containing train/validation paths and class names.',base_model:'Pretrained model used as the starting point for training.',epochs:'Number of complete passes over the training dataset.',image_size:'Square image size used during training.',output_onnx:'Output path for the exported trained ONNX model.',
id:'Numeric identifier of this pattern, object, node, transport, or marker.',threshold:'Minimum normalized score required for this criterion.',overall_threshold:'Minimum combined score required to accept a composite object.',weight:'Relative contribution of this criterion; zero disables its contribution.',goal:'Ideal criterion value that receives the highest score.',
size:'Size-matching criteria for a composite-object node.',size_measure:'Blob property used for relative size comparisons, such as area, width, or maximum axis.',circularity:'Circularity-matching criteria for a composite-object node.',inertia:'Inertia-ratio matching criteria for a composite-object node.',convexity:'Convexity-matching criteria for a composite-object node.',angle:'Orientation-matching criteria in degrees.',
min:'Lowest value accepted by this criterion.',max:'Highest value accepted by this criterion.',nodes:'Primitive parts required to form this composite object.',links:'Spatial relationships required between composite-object parts.',length_absolute:'Allowed absolute distance between linked parts, in pixels.',length_relative:'Allowed distance relative to the base part size.',angle_absolute:'Allowed absolute direction between linked parts, in degrees.',angle_relative:'Allowed direction relative to the base link, in degrees.'
};
const ruLabels={
enabled:'Включено',device:'Устройство',baud:'Скорость UART, бит/с',format:'Формат',host:'Адрес получателя',port:'Порт',max_objects:'Максимум объектов',blob_detection:'Детекция blobs',aruco_detection:'Детекция ArUco',object_detection:'Детекция объектов',line_detection:'Детекция линий',circle_detection:'Детекция окружностей',general_params:'Общие параметры',transports:'Транспортные протоколы',uart_binary:'Бинарный UART',processing_mode:'Режим обработки',ui_language:'Язык интерфейса',debug_mode:'Отладочный режим',camera_rotation:'Поворот камеры, градусы',exposure_ev:'Экспозиция, EV',white_balance_bgr:'Баланс белого [B, G, R]',contrast:'Контрастность',brightness:'Яркость',enable_one_color_detection:'Детекция отдельных цветовых областей',enable_multicolor_detection:'Детекция связанных объектов',max_composite_objects:'Максимум связанных объектов',one_color_patterns:'Цветовые шаблоны',multicolor_patterns:'Шаблоны связанных объектов',min_area:'Минимальная площадь, пикс²',max_area:'Максимальная площадь, пикс²',min_width:'Минимальная ширина, пикс',min_height:'Минимальная высота, пикс',lower_range:'Нижняя граница YCrCb [Y, Cr, Cb]',upper_range:'Верхняя граница YCrCb [Y, Cr, Cb]',min_circularity:'Минимальная округлость',max_circularity:'Максимальная округлость',min_inertia:'Минимальная инерция',max_inertia:'Максимальная инерция',min_convexity:'Минимальная выпуклость',max_convexity:'Максимальная выпуклость',min_vertices:'Минимум вершин',max_vertices:'Максимум вершин',polygon_approximation:'Аппроксимация контура',dictionary:'Словарь ArUco',marker_length:'Размер маркера, м',allowed_ids:'Разрешённые ID',model_onnx:'Файл модели ONNX',model_rknn:'Файл модели RKNN',class_names_file:'Файл названий классов',input_width:'Ширина входа, пикс',input_height:'Высота входа, пикс',confidence_threshold:'Порог уверенности',nms_threshold:'Порог NMS IoU',output_layout:'Расположение данных выхода',output_attributes:'Количество атрибутов выхода',output_has_objectness:'Выход содержит objectness',min_radius:'Минимальный радиус, пикс',max_radius:'Максимальный радиус, пикс',distance:'Минимальное расстояние центров, пикс',min_angle:'Минимальный угол, градусы',max_angle:'Максимальный угол, градусы',max_lines:'Максимум линий',threshold:'Порог',overall_threshold:'Общий порог',weight:'Вес',goal:'Целевое значение',size:'Размер',size_measure:'Способ измерения размера',nodes:'Компоненты',links:'Связи',length_absolute:'Абсолютная длина',length_relative:'Относительная длина',angle_absolute:'Абсолютный угол',angle_relative:'Относительный угол'};
Object.assign(labels,{web_preview:'Web preview',max_width:'Maximum preview width, px'});
Object.assign(hints,{web_preview:'Controls the shared MJPEG cache used by all web clients.',max_width:'Frames wider than this value are downscaled before JPEG encoding.'});
Object.assign(ruLabels,{web_preview:'Веб-просмотр',jpeg_quality:'Качество JPEG, 30–95',max_fps:'Максимальная частота, FPS',max_width:'Максимальная ширина, пикс',
  canny_threshold1:'Нижний порог Canny',canny_threshold2:'Верхний порог Canny',canny_aperture_size:'Размер ядра Canny, пикс',canny_l2_gradient:'Точный градиент L2',
  hough_rho:'Шаг Хафа по расстоянию, пикс',hough_theta:'Шаг Хафа по углу, рад',hough_threshold:'Порог голосов Хафа',hough_min_line_length:'Минимальная длина линии, пикс',hough_max_line_gap:'Максимальный разрыв линии, пикс',
  roi_x:'ROI X, доля кадра',roi_y:'ROI Y, доля кадра',roi_width:'Ширина ROI, доля кадра',roi_height:'Высота ROI, доля кадра',hough_param1:'Порог границ',hough_param2:'Порог аккумулятора',
  blob_id:'ID цветовых шаблонов',min:'Минимум',max:'Максимум',circularity:'Округлость',inertia:'Инерция',convexity:'Выпуклость',angle:'Угол, градусы',id:'ID',color_model:'Цветовая модель',
  system_admin:'Системное администрирование',token:'Токен администратора',file_root:'Корень файлов',terminal_enabled:'Разрешить терминал',
  udp_metadata:'Метаданные UDP',udp_video:'Видео UDP',usb_stream:'Поток USB',uart_dxl:'UART DXL',metadata:'Передавать метаданные',video:'Передавать видео',packet_size:'Размер UDP-пакета, байт',rs485:'Управление направлением RS-485',startup_push:'Отправлять метаданные автоматически',push_interval_ms:'Интервал отправки, мс',eeprom_file:'Файл EEPROM DXL',
  data_yaml:'Описание датасета YOLO',base_model:'Базовая модель',epochs:'Эпохи обучения',image_size:'Размер изображения обучения, пикс',output_onnx:'Выходной файл ONNX',class_names:'Названия классов',
  min_luminance:'Минимальная яркость Y, 0–255',max_luminance:'Максимальная яркость Y, 0–255',min_chrominance_red:'Минимум Cr, 0–255',max_chrominance_red:'Максимум Cr, 0–255',min_chrominance_blue:'Минимум Cb, 0–255',max_chrominance_blue:'Максимум Cb, 0–255',
  resize_size:'Размер до центральной обрезки, пикс',center_crop:'Центральная обрезка вместо растяжения',swap_rb:'Поменять каналы R и B'});
function fieldLabel(key){return language==='ru'?(ruLabels[key]||labels[key]||key.replaceAll('_',' ')):(labels[key]||key.replaceAll('_',' ').replace(/^./,c=>c.toUpperCase()));}
// Пустая строка, если подробного описания нет: тогда у подписи нет ни подсказки, ни курсора «?».
// У max_objects в transports.uart_binary свой смысл — предел объектов в пакете, а не детектора.
const uartPacketHint={ru:'Сколько объектов кадра попадает в один пакет бинарного UART: передаются первые N объектов (у YOLO — самые уверенные), остальные в пакет не входят. Допустимо 1–20: большее значение уменьшается до 20.',
  en:'How many objects of a frame go into one binary UART packet: the first N are sent (for YOLO, the most confident ones), the rest are left out. Allowed range 1–20: a larger value is reduced to 20.'};
function fieldHint(key,path){if(key==='max_objects'&&path&&path[0]==='transports'&&path[1]==='uart_binary')return uartPacketHint[language==='ru'?'ru':'en'];
  const base=(language==='ru'?ruHints[key]:hints[key])||'',section=path&&path.length===2?(stockHints[language]||stockHints.en)[path[0]]:null,stock=section&&section[key];return stock?(base?base+' ':'')+stock:base;}
function t2(ru,en){return language==='ru'?ru:en;}
function contextualFieldLabel(key,path){
  if(path[0]==='transports'&&path[1]==='uart_binary')return((language==='ru'?{enabled:'Включить метаданные UART',max_objects:'Максимум объектов в пакете'}:{enabled:'Enable UART metadata',max_objects:'Maximum objects per packet'})[key]||fieldLabel(key));
  return fieldLabel(key);
}
function clampByte(v){return Math.max(0,Math.min(255,Math.round(v)));}
function yCrCbToHex(v){
  const y=v[0],cr=v[1]-128,cb=v[2]-128;
  const r=clampByte(y+1.403*cr),g=clampByte(y-.714*cr-.344*cb),b=clampByte(y+1.773*cb);
  return '#'+[r,g,b].map(x=>x.toString(16).padStart(2,'0')).join('');
}
function hexToYCrCb(hex){
  const r=parseInt(hex.slice(1,3),16),g=parseInt(hex.slice(3,5),16),b=parseInt(hex.slice(5,7),16);
  const y=.299*r+.587*g+.114*b;
  return [clampByte(y),clampByte((r-y)*.713+128),clampByte((b-y)*.564+128)];
}
function pathInput(path){
  const encoded=JSON.stringify(path);
  return [...document.querySelectorAll('[data-path]')].find(e=>e.dataset.path===encoded);
}
)HTML"
#include "web/vendor/hsluv/hsluv_js.hpp"
#include "web/blob_color_picker_js.hpp"
#include "web/param_meta_js.hpp"
R"HTML(
function fieldRow(key,val,path){
  const r=el('div','row'), l=el('label'), text=el('span'), hint=fieldHint(key,path);
  text.textContent=contextualFieldLabel(key,path); l.appendChild(text); r.appendChild(l);
  // «?» и подсказка — только на самом тексте подписи и только когда есть описание
  if(hint){text.className='help';text.title=hint+' JSON key: '+key;}
  const meta=fieldMeta(key,path,val);
  let i;
  if(meta.options&&(typeof val==='number'||typeof val==='string')){
    // Список допустимых значений: свободный ввод ломал детектор (например,
    // canny_aperture_size=4 -> исключение OpenCV в потоке обработки).
    i=el('select');i.dataset.t=typeof val==='number'?'n':'s';
    const options=meta.options.slice();
    if(!options.some(o=>String(o[0])===String(val)))options.unshift([val,String(val)+t2(' (недопустимо)',' (invalid)')]);
    options.forEach(([value,text])=>{const o=el('option');o.value=String(value);o.textContent=text;o.selected=String(value)===String(val);i.appendChild(o);});
    if(key==='ui_language'&&path[0]==='general_params')i.onchange=()=>setLanguage(i.value);
  }else{
    i=el('input');
    if(typeof val==='boolean'){i.type='checkbox';i.checked=val;i.dataset.t='b';}
    else if(typeof val==='number'){i.type='number';i.value=val;i.dataset.t='n';
      i.step=String(meta.step);if(meta.min!==undefined)i.min=meta.min;if(meta.max!==undefined)i.max=meta.max;}
    else if(Array.isArray(val)){i.type='text';i.value=val.join(', ');i.dataset.t='a';
      i.dataset.num=val.every(x=>typeof x==='number')?'1':'0';}
    else if((key==='draw_color'||key==='contour_color'||key==='text_color')&&/^#[0-9a-f]{6}$/i.test(val)){i.type='color';i.value=val.toLowerCase();i.dataset.t='s';}
    else{i.type='text';i.value=val;i.dataset.t='s';}
  }
  i.title=hint?text.title:'JSON key: '+key; i.dataset.path=JSON.stringify(path); r.appendChild(i);
  if(path.length===4&&path[0]==='blob_detection'&&path[1]==='one_color_patterns'&&['lower_range','upper_range'].includes(key)){
    i.type='hidden';l.hidden=true;
    if(key==='lower_range')addBlobColorPicker(r,path,val);else r.hidden=true;
  }
  return r;
}
)HTML"
#include "web/linked_editor_js.hpp"
R"HTML(
// Форма перестраивается при каждом изменении конфигурации; раскрытые разделы
// запоминаются по пути параметра и после перестройки остаются раскрытыми.
const detailsState={};
function keepOpen(d,key,open){d.dataset.key=key;d.open=key in detailsState?detailsState[key]:!!open;}
// Цвета разметки по классам (classification, object_detection): строка на класс —
// название, цвет подписи, цвет рамки и, для сегментации, цвет маски и контура.
const classColorSections={classification:['label_color','box_color'],object_detection:['label_color','box_color','contour_color']};
const classColorDefault='#00dc00';
function editClassColors(section,change){cfgObj=collect();change(cfgObj[section].class_colors);render();}
function renderClassColors(parent,section,list){
  const keys=classColorSections[section],names={label_color:t2('Подпись','Label'),box_color:t2('Рамка','Box'),contour_color:t2('Маска и контур','Mask and contour')};
  const d=el('details');keepOpen(d,JSON.stringify([section,'class_colors']),false);
  const s=el('summary'),caption=el('span','help');caption.textContent=t2('Цвета классов','Class colors')+' ['+list.length+']';
  caption.title=t2('Свои цвета подписи, рамки и контура для отдельных классов на изображении «Результат детекции». Класс указывается названием, как в подписи на кадре, или номером. Класс без записи рисуется цветом по умолчанию. Результат классификации ниже порога уверенности рисуется цветом класса, приглушённым к серому. На распознавание и метаданные не влияет.','Custom label, box and contour colors for individual classes on the result image. A class is given by its name, as in the label on the frame, or by its number. A class without an entry keeps the default color. A classification result below the score threshold is drawn in the class color dimmed towards gray. Does not affect detection or metadata.')+' JSON key: class_colors';
  s.appendChild(caption);d.appendChild(s);
  const body=el('div','body'),known=el('datalist');known.id='classNames-'+section;
  ((cfgObj[section]||{}).class_names||[]).forEach(name=>{const o=el('option');o.value=name;known.appendChild(o);});body.appendChild(known);
  list.forEach((entry,index)=>{
    const row=el('div','row classColorRow'),name=el('input');name.type='text';name.value=entry.class;name.placeholder=t2('название или номер класса','class name or number');
    name.setAttribute('list',known.id);name.dataset.t='s';name.dataset.path=JSON.stringify([section,'class_colors',index,'class']);row.appendChild(name);
    keys.forEach(key=>{const label=el('label'),text=el('span'),color=el('input');text.textContent=names[key];color.type='color';color.value=entry[key];color.dataset.t='s';
      color.dataset.path=JSON.stringify([section,'class_colors',index,key]);label.appendChild(text);label.appendChild(color);row.appendChild(label);});
    const remove=el('button','danger');remove.textContent=tr('remove');remove.onclick=()=>editClassColors(section,colors=>colors.splice(index,1));row.appendChild(remove);body.appendChild(row);});
  const add=el('button');add.textContent='+ '+t2('Добавить класс','Add class');
  add.onclick=()=>{detailsState[JSON.stringify([section,'class_colors'])]=true;editClassColors(section,colors=>colors.push({class:''}));};body.appendChild(add);
  d.appendChild(body);parent.appendChild(d);
}
function buildForm(obj,path,parent,open){
  for(const k of Object.keys(obj)){
    if(k==='class_colors'&&path.length===1&&classColorSections[path[0]]&&Array.isArray(obj[k])){renderClassColors(parent,path[0],obj[k]);continue;}
    if(path.length===3&&path[0]==='blob_detection'&&path[1]==='one_color_patterns'&&(k==='color_model'||legacyBlobColorFields.includes(k)))continue;
    const v=obj[k], p=path.concat([k]);
    const isObj=v&&typeof v==='object'&&!Array.isArray(v);
    const isObjArr=Array.isArray(v)&&v.some(x=>x&&typeof x==='object');
    if(isObj||isObjArr){
      const d=el('details'); keepOpen(d,JSON.stringify(p),open);
      const s=el('summary'); s.textContent=fieldLabel(k)+(isObjArr?' ['+v.length+']':''); d.appendChild(s);
      const b=el('div','body'); d.appendChild(b);
      if(isObj) buildForm(v,p,b,false);
      else v.forEach((item,idx)=>{
        if(item&&typeof item==='object'){
          const dd=el('details'), ss=el('summary'); keepOpen(dd,JSON.stringify(p.concat([idx])),false);
          ss.textContent='['+idx+']'+(item.id!==undefined?'  id='+item.id:'');
          dd.appendChild(ss);
          const bb=el('div','body'); dd.appendChild(bb);
          buildForm(item,p.concat([idx]),bb,false); b.appendChild(dd);
        }else b.appendChild(fieldRow('['+idx+']',item,p.concat([idx])));
      });
      parent.appendChild(d);
    }else parent.appendChild(fieldRow(k,v,p));
  }
}
const cameraDefaults={brightness:0,contrast:1,color_preset:'natural'};
function renderEqualizer(parent){
  const box=el('section','linkedEditor cameraControls'),button=el('button'),status=el('span','hint');
  button.type='button';button.id='equalizeBrightness';
  button.textContent=t2('Выровнять яркость','Equalize brightness');
  status.setAttribute('role','status');
  status.textContent=t2('Подстроить камеру 1 под камеру 0 по текущему видео. Сначала примените изменения.',
    'Match camera 1 to camera 0 using live frames. Apply any pending edits first.');
  button.onclick=async()=>{
    if(button.disabled)return;
    button.disabled=true;
    status.textContent=t2('Измерение яркости…','Measuring brightness…');
    try{
      const response=await fetch('/equalize-brightness',{method:'POST'});
      const result=await response.json();
      if(result.error){
        const errors={
          busy:t2('Измерение уже выполняется.','Measurement already in progress.'),
          frames:t2('Нужны кадры с обеих камер.','Both cameras must be streaming.'),
          changed:t2('Настройки изменились. Повторите измерение.','Settings changed. Try again.'),
          unstable:t2('Не удалось выровнять яркость. Удерживайте сцену неподвижной и повторите.','Could not match brightness. Keep the scene still and retry.')
        };
        status.textContent=errors[result.error]||t2('Ошибка измерения','Measurement failed');
        return;
      }
      if(!response.ok||!Number.isFinite(result.brightness))throw Error();
      cfgObj.general_params.camera1.brightness=result.brightness;
      const input=document.getElementById('camera1-brightness');
      if(input){input.value=result.brightness;input.oninput();}
      status.textContent='Y₀ '+result.camera0.toFixed(1)+' · Y₁ '+result.camera1.toFixed(1)+' · '+
        t2('Нажмите «Сохранить» для записи настроек.','Click Save to keep the adjustment.');
    }catch{status.textContent=t2('Ошибка измерения. Проверьте соединение.','Measurement failed. Check the connection.');}
    finally{button.disabled=false;}
  };
  box.appendChild(button);box.appendChild(status);parent.appendChild(box);
}
const sensorDefaults={awb:'auto',red:256,green:256,blue:256,exposure:'auto',target:110,exposure_us:10000,gain:64,digital_pct:100};
function renderSensorControls(box,params,path){
  const rows={},inputs={};
  function add(key,label,lo,hi){
    const row=rows[key]=el('div','row'),caption=el('label');
    const input=inputs[key]=el(lo===undefined?'select':'input');
    input.id=path.join('-')+'-sensor-'+key;
    caption.htmlFor=input.id;caption.textContent=label;
    input.dataset.path=JSON.stringify([...path,'sensor',key]);
    if(lo===undefined){
      input.dataset.t='s';
      for(const value of ['auto','manual']){
        const opt=el('option');opt.value=value;
        opt.textContent=value==='auto'?t2('Авто','Auto'):t2('Вручную','Manual');
        input.appendChild(opt);
      }
    }else{
      input.type='number';input.min=lo;input.max=hi;input.step=1;input.required=true;
      input.dataset.t='n';input.title=lo+'–'+hi;
    }
    input.value=params.sensor[key];row.appendChild(caption);row.appendChild(input);box.appendChild(row);
  }
  add('awb',t2('Баланс белого','White balance (AWB)'));
  add('red',t2('Красный, 256 = 1×','Red, 256 = 1×'),128,1023);
  add('green',t2('Зелёный, 256 = 1×','Green, 256 = 1×'),128,1023);
  add('blue',t2('Синий, 256 = 1×','Blue, 256 = 1×'),128,1023);
  add('exposure',t2('Экспозиция','Exposure'));
  add('target',t2('Цель яркости, Y','Target luminance, Y'),20,220);
  add('exposure_us',t2('Выдержка, мкс','Shutter, µs'),100,33000);
  add('gain',t2('Усиление, 16 = 1×','Analog gain, 16 = 1×'),16,248);
  add('digital_pct',t2('Цифровое усиление, %','Digital gain, %'),100,500);
  function update(){
    for(const key of ['red','green','blue'])rows[key].hidden=inputs.awb.value==='auto';
    rows.target.hidden=inputs.exposure.value!=='auto';
    for(const key of ['exposure_us','gain','digital_pct'])rows[key].hidden=!rows.target.hidden;
    for(const key in rows){
      if(rows[key].hidden && inputs[key].checkValidity && !inputs[key].checkValidity())
        inputs[key].value=params.sensor[key];
    }
  }
  inputs.awb.onchange=inputs.exposure.onchange=update;update();
  const extra=el('details'),summary=el('summary');
  summary.textContent=t2('Программная коррекция','Software adjustments');extra.appendChild(summary);
  const trims={};
  for(const key of ['exposure_ev','white_balance_bgr']){
    const row=fieldRow(key,params[key],[...path,key]);
    trims[key]=row.querySelector('[data-path]');extra.appendChild(row);
  }
  box.appendChild(extra);
  return ()=>{
    for(const key in inputs)inputs[key].value=sensorDefaults[key];
    trims.exposure_ev.value=0;trims.white_balance_bgr.value='1, 1, 1';update();
  };
}
function renderCameraControls(parent,params,camera){
  const path=camera===1?['general_params','camera1']:['general_params'];
  const box=el('section','linkedEditor cameraControls'),title=el('h4');
  title.textContent=camera===undefined?t2('Настройки камеры','Camera settings'):t2('Камера ','Camera ')+camera;
  box.appendChild(title);
  const controls={};
  for(const key of Object.keys(cameraDefaults)){
    const row=fieldRow(key,params[key],[...path,key]);
    const input=row.querySelector('[data-path]'),label=row.querySelector('label');
    input.id='camera'+(camera??'')+'-'+key;label.htmlFor=input.id;
    if(input.type==='number'){
      const slider=el('input');slider.type='range';slider.min=input.min;
      slider.max=key==='contrast'?3:input.max;slider.step=input.step;slider.value=input.value;
      slider.setAttribute('aria-label',label.textContent);
      slider.oninput=()=>{input.value=slider.value;};
      input.oninput=()=>{slider.value=input.value;};
      row.insertBefore(slider,input);
    }
    controls[key]=input;
    box.appendChild(row);
  }
  const resetSensor=camera===undefined?null:renderSensorControls(box,params,path);
  const reset=el('button'),note=el('span','hint');
  reset.type='button';reset.textContent=t2('Сбросить настройки камеры','Reset camera settings');
  reset.onclick=()=>{if(resetSensor)resetSensor();for(const [key,value] of Object.entries(cameraDefaults)){
    const input=controls[key];input.value=value;if(input.oninput)input.oninput();
  }};
  note.textContent=camera===1?t2('Камера 1 работает независимо. Детектор использует камеру 0.',
    'Camera 1 has separate settings. Detection uses camera 0.'):
    t2('«Применить» меняет видео и вход детектора. «Сохранить» сохраняет настройки после перезапуска.',
    'Apply updates the preview and detector input. Save keeps the settings after restart.');
  box.appendChild(note);box.appendChild(reset);parent.appendChild(box);
}
function render(){
  normalizeConfig(cfgObj);
  const rawMode=document.getElementById('raw').checked;
  document.getElementById('cfg').style.display=rawMode?'':'none';
  document.getElementById('form').style.display=rawMode?'none':'';
  if(rawMode){document.getElementById('cfg').value=JSON.stringify(cfgObj,null,2);return;}
  const showAll=document.getElementById('all').checked;
  const f=document.getElementById('form');
  f.querySelectorAll('details[data-key]').forEach(d=>detailsState[d.dataset.key]=d.open);
  f.innerHTML='';
  if(paramTab==='stereo')return;
  if(paramTab==='detector'&&cur==='blob_detection'&&!showAll)renderLinkedBlobEditor(f);
  if(paramTab==='detector'&&stockModels[cur]&&cfgObj[cur]&&!showAll)renderStockModelButton(f,cur);
  const sub={};
  if(paramTab==='general'){
    const dual=platformBoard==='mtv3';
    if(dual)renderEqualizer(f);
    renderCameraControls(f,cfgObj.general_params,dual?0:undefined);
    if(dual)renderCameraControls(f,cfgObj.general_params.camera1,1);
    renderFocusControls(f);
    sub.general_params={...cfgObj.general_params};
    if(dual)for(const key of ['focus','camera1','sensor','exposure_ev','white_balance_bgr'])delete sub.general_params[key];
    for(const key of Object.keys(cameraDefaults))delete sub.general_params[key];
  }
  else if(paramTab==='uart'){
    const info=el('div','linkedEditor');info.textContent=language==='ru'?'Облегчённый бинарный UART: AA 55 | длина данных (uint16 LE) | ID сообщения | данные | CRC-16/CCITT | 55. Пакеты детекции отправляются автоматически после обработки каждого кадра.':'Lightweight binary UART: AA 55 | payload length (uint16 LE) | message ID | payload | CRC-16/CCITT | 55. Detection packets are sent automatically after each processed frame.';f.appendChild(info);
    sub.transports={uart_binary:((cfgObj.transports||{}).uart_binary||{})};
  }
  else Object.keys(cfgObj).filter(k=>k!=='general_params'&&(showAll||k===cur)).forEach(k=>sub[k]=cfgObj[k]);
  buildForm(sub,[],f,true);
  drawSelection();
}
function collect(){
  const o=JSON.parse(JSON.stringify(cfgObj));
  document.querySelectorAll('[data-path]').forEach(i=>{
    const p=JSON.parse(i.dataset.path);
    let t=o; for(let k=0;k<p.length-1;k++) t=t[p[k]];
    const last=p[p.length-1];
    if(i.dataset.t==='b') t[last]=i.checked;
    else if(i.dataset.t==='n') t[last]=parseFloat(i.value);
    else if(i.dataset.t==='a'){
      const parts=i.value.split(',').map(s=>s.trim()).filter(s=>s!=='');
      t[last]=i.dataset.num==='1'?parts.map(Number):parts;
    }else t[last]=i.value;
  });
  return o;
}
// Цвет разметки детектора на кадре результата. В конфигурациях, сохранённых до
// появления параметра, его нет: подставляется прежний цвет, чтобы поле было в форме.
const drawColorDefaults={line_detection:'#ffffff',circle_detection:'#00ff00',aruco_detection:'#00ff00'};
function normalizeConfig(config){
  config.general_params=Object.assign({},cameraDefaults,config.general_params);
  if(typeof platformBoard!=='undefined' && platformBoard==='mtv3'){
    const g=config.general_params;
    g.camera1=Object.assign({},cameraDefaults,g.camera1);
    for(const p of [g,g.camera1]){
      p.sensor=Object.assign({},sensorDefaults,p.sensor);
      p.exposure_ev??=0;
      p.white_balance_bgr??=[1,1,1];
    }
  }
  Object.entries(classColorSections).forEach(([section,keys])=>{const s=(config||{})[section];if(!s||typeof s!=='object')return;
    if(!Array.isArray(s.class_colors))s.class_colors=[];
    s.class_colors.forEach(entry=>{if(entry.class===undefined)entry.class='';entry.class=String(entry.class);
      keys.forEach(key=>{if(!/^#[0-9a-f]{6}$/i.test(entry[key]||''))entry[key]=classColorDefault;});});});
  if((config||{}).blob_detection)delete config.blob_detection.draw_color;   // у blobs цвета заданы в шаблонах
  Object.entries(drawColorDefaults).forEach(([section,color])=>{const s=(config||{})[section];if(s&&typeof s==='object'&&s.draw_color===undefined)s.draw_color=color;});
  // Подпись ID ArUco: без text_color сервер берёт цвет рамки с переставленными синим и
  // зелёным каналами (#RRGGBB -> #RRBBGG), как прежний cv::aruco::drawDetectedMarkers.
  const aruco=(config||{}).aruco_detection;
  if(aruco&&typeof aruco==='object'&&aruco.text_color===undefined&&/^#[0-9a-f]{6}$/i.test(aruco.draw_color||''))
    aruco.text_color='#'+aruco.draw_color.slice(1,3)+aruco.draw_color.slice(5,7)+aruco.draw_color.slice(3,5);
  (((config||{}).blob_detection||{}).one_color_patterns||[]).forEach(pattern=>{
    if(pattern.enabled===undefined)pattern.enabled=true;
    if(pattern.draw_color===undefined)pattern.draw_color='#00ff00';
    if(pattern.contour_color===undefined)pattern.contour_color='#ffff00';
    normalizeBlobColor(pattern);
  });
  return config;
}
function load(){fetch('/config').then(r=>r.json()).then(j=>{
  cfgObj=normalizeConfig(j);
  // Язык, выбранный на странице, не сбрасывается перезагрузкой конфигурации (смена режима,
  // откат): он остаётся в форме и попадёт в файл при «Сохранить».
  if(languageChosen&&cfgObj.general_params)cfgObj.general_params.ui_language=language;
  else language=(j.general_params||{}).ui_language==='en'?'en':'ru';
  cur=(j.general_params||{}).processing_mode||cur;applyLocalization();mark();render();});}
function current(){
  if(!document.getElementById('raw').checked){
    const invalid=[...document.querySelectorAll('.cameraControls input[data-path]')].find(i=>!i.checkValidity());
    if(invalid){invalid.reportValidity();return null;}
  }
  if(!document.getElementById('raw').checked){const invalid=[...document.querySelectorAll('.blobColorEditor input')].find(i=>!i.checkValidity());if(invalid){invalid.reportValidity();return null;}}
  if(document.getElementById('raw').checked){
    try{return normalizeConfig(JSON.parse(document.getElementById('cfg').value));}
    catch(e){st.textContent=t2('Некорректный JSON: ','Invalid JSON: ')+e.message;return null;}
  }
  return collect();
}
// «Вернуть стандартную модель»: подставляет параметры модели, с которой
// поставляется устройство (см. stockModels), и сразу применяет их. В файл
// конфигурации они попадают только по «Сохранить»; «Откатить» возвращает прежние.
let platformBoard='host';
)HTML"
#include "web/focus_js.hpp"
R"HTML(
function restoreStockModel(section){
  cfgObj=collect();Object.assign(cfgObj[section],stockModels[section](platformBoard));render();send('/apply');
}
function renderStockModelButton(parent,section){
  const box=el('div','linkedEditor'),button=el('button'),note=el('span','hint');
  button.textContent=t2('Вернуть стандартную модель','Restore the stock model');
  button.title=t2('Подставляет пути, имена классов и параметры входа и выхода стандартной модели вместо своей обученной и сразу применяет их. Области классификации и пороги не меняет. Чтобы изменение осталось после перезапуска, нажмите «Сохранить»; «Откатить» возвращает сохранённую конфигурацию.','Fills in the paths, class names and input/output parameters of the stock model instead of your trained one and applies them at once. Classification regions and thresholds are kept. Press Save to keep the change after a restart; Revert restores the saved configuration.');
  button.onclick=()=>restoreStockModel(section);
  note.textContent=' '+(section==='object_detection'?'yolo11n (COCO)':'SqueezeNet 1.1 (ImageNet)');
  box.appendChild(button);box.appendChild(note);parent.appendChild(box);
  if(section==='object_detection'){
    const ssd=el('button');
    ssd.id='applySsd';ssd.hidden=platformBoard!=='mtv3';
    ssd.textContent=t2('Применить SSD Inception V2','Apply SSD Inception V2');
    ssd.title=t2('Вход 300×300, COCO. Для сохранения нажмите «Сохранить».','300×300 COCO detector. Press Save to keep the change.');
    ssd.onclick=()=>{
      cfgObj=collect();
      Object.assign(cfgObj[section],{
        model_rknn:'/opt/seesharp/ssd/ssd_inception_v2_rv1109_rv1126.rknn',
        class_names_file:'/opt/seesharp/ssd/coco_labels_list.txt',class_names:[],
        input_width:300,input_height:300,mask_coefficients:0
      });
      render();send('/apply');
    };
    box.appendChild(ssd);
  }
}
function send(ep){
  const o=current(); if(!o)return;
  fetch(ep,{method:'POST',headers:admHeaders(),body:JSON.stringify(o,null,2)})
    .then(r=>r.text()).then(t=>{st.textContent=serverText(t);
      adminInfo();if(ep==='/config')load(); else {cfgObj=o;cur=(o.general_params||{}).processing_mode||cur;mark();}});
}
// Незавершённые действия на видео (обводка контура, сборка объекта по кадру)
// относятся к правкам, которые откат отменяет: они сбрасываются вместе с ними.
function clearLinkedOverlay(){selectionStart=null;selectionPolygon=null;linkedAction=null;drawSelection();}
function revert(){fetch('/revert').then(r=>r.text()).then(t=>{st.textContent=serverText(t);adminInfo();clearLinkedOverlay();load();});}
// Сервер отвечает на /apply, /config, /mode и /revert текстом на русском; для
// английского интерфейса постоянные части ответа переводятся здесь.
const serverPhrases=[['применено, но НЕ сохранено: ','applied but NOT saved: '],[' (НЕ сохранено: ',' (NOT saved: '],[' (сохранено)',' (saved)'],
  ['не применилось: ','not applied: '],['применено (до перезапуска)','applied (until restart)'],['сохранено в ','saved to '],[' (действует после перезапуска)',' (kept after restart)'],
  ['невалидный json: ','invalid JSON: '],['восстановлен сохранённый конфиг','saved configuration restored'],['ошибка записи ','write error: '],['не могу открыть ','cannot open '],['ошибка: ','error: ']];
function serverText(text){return language==='ru'?text:serverPhrases.reduce((result,[ru,en])=>result.split(ru).join(en),text);}
function admHeaders(){return {'X-Admin-Token':document.getElementById('admToken').value};}
function adminShow(t){try{admOut.value=JSON.stringify(JSON.parse(t),null,2);}catch(e){admOut.value=t;}}
function adminGet(view){fetch('/admin/'+view,{headers:admHeaders()}).then(r=>r.text()).then(adminShow);}
function adminPost(body){fetch('/admin',{method:'POST',headers:admHeaders(),body:JSON.stringify(body)})
  .then(r=>r.text()).then(adminShow);}
function adminNetwork(){try{adminPost(JSON.parse(admNet.value));}catch(e){adminShow(e.message);}}
// Администрирование есть только на модуле (MTV3/CM5): в хостовой сборке панель
// скрыта, а при выключенном терминале его кнопка недоступна.
function adminInfo(){return fetch('/admin/info',{cache:'no-store'}).then(r=>r.json()).then(info=>{platformBoard=info.board||'host';
  if(platformBoard==='mtv3'){sourceSwitch.hidden=false;document.getElementById('stereoTab').hidden=false;requestFocus();}
  const ssd=document.getElementById('applySsd');if(ssd)ssd.hidden=platformBoard!=='mtv3';
  document.getElementById('adminPanel').hidden=!info.available;
  document.getElementById('admCmd').disabled=document.getElementById('admRun').disabled=!info.terminal_enabled;
  document.getElementById('admTerminalOff').hidden=!!info.terminal_enabled;}).catch(()=>{});}
adminInfo().then(load);
pollBlobDiagnostics();
</script></body></html>)HTML";

using platform::socket_t;

static bool sendAll(socket_t socketFd, const char* data, size_t size)
{
    while (size > 0)
    {
        const long sent = platform::socketSend(socketFd, data, size);
        if (sent < 0 && platform::socketInterrupted(platform::socketError()))
            continue;
        if (sent <= 0)
            return false;
        data += sent;
        size -= static_cast<size_t>(sent);
    }
    return true;
}

static void sendResp(socket_t c, const char* type, const std::string& body)
{
    char hdr[256];
    int k = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.0 200 OK\r\nContent-Type: %s\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n",
                     type, body.size());
    if (sendAll(c, hdr, static_cast<size_t>(k)))
        sendAll(c, body.data(), body.size());
}

// Ответ с произвольным статусом и дополнительными заголовками
static void sendReply(socket_t c, int status, const char* type, const std::string& body,
                      const std::string& extraHeaders = "")
{
    const char* reason = status == 200 ? "OK" : status == 400 ? "Bad Request"
                       : status == 404 ? "Not Found" : status == 409 ? "Conflict"
                       : status == 413 ? "Payload Too Large" : status == 507 ? "Insufficient Storage"
                       : "Error";
    std::string hdr = "HTTP/1.0 " + std::to_string(status) + " " + reason +
                      "\r\nContent-Type: " + type + "\r\nContent-Length: " +
                      std::to_string(body.size()) + "\r\n" + extraHeaders +
                      "Connection: close\r\n\r\n";
    if (sendAll(c, hdr.data(), hdr.size()))
        sendAll(c, body.data(), body.size());
}

// Потоковая отдача файла (zip датасета, миниатюры) кусками по 64 KiB
static void sendFile(socket_t c, const char* type, const std::string& path,
                     const std::string& extraHeaders)
{
    std::ifstream in(path, std::ios::binary);
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (!in || error)
    {
        sendReply(c, 404, "application/json", R"({"error":"file not found"})");
        return;
    }
    std::string hdr = std::string("HTTP/1.0 200 OK\r\nContent-Type: ") + type +
                      "\r\nContent-Length: " + std::to_string(size) + "\r\n" + extraHeaders +
                      "Connection: close\r\n\r\n";
    if (!sendAll(c, hdr.data(), hdr.size()))
        return;
    std::vector<char> buffer(64 * 1024);
    while (in)
    {
        in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize got = in.gcount();
        if (got > 0 && !sendAll(c, buffer.data(), static_cast<size_t>(got)))
            return;
    }
}

static void sendMjpegStream(socket_t c, PreviewStream stream)
{
    struct ClientGuard
    {
        explicit ClientGuard(int stream) : stream_(stream)
        {
            std::lock_guard<std::mutex> lock(gPreviewMutex);
            ++gPreviewStreamClients[stream_];
            if (stream_ != Source1) ++gPreviewClients;
#ifdef MTV3_BOARD
            else gSource1Wanted.notify_all();
#endif
        }
        ~ClientGuard()
        {
            if (stream_ != Source1) --gPreviewClients;
            --gPreviewStreamClients[stream_];
        }
        int stream_;
    } clientGuard(stream);
    static constexpr char header[] =
        "HTTP/1.0 200 OK\r\n"
        "Content-Type: multipart/x-mixed-replace; boundary=frame\r\n"
        "Cache-Control: no-store, no-cache, must-revalidate\r\n"
        "Pragma: no-cache\r\n"
        "Connection: close\r\n\r\n";
    if (!sendAll(c, header, sizeof(header) - 1))
        return;

    uint64_t sentSequence = 0;
    while (true)
    {
        std::string jpeg;
        {
            std::unique_lock<std::mutex> lock(gPreviewMutex);
            const auto& sequence = stream == Source1 ? gSource1Sequence : gPreviewJpegSequence;
            gPreviewJpegReady.wait_for(lock, std::chrono::seconds(2), [&] {
                return !gPreviewRunning || !gPreviewEnabled || sequence != sentSequence;
            });
            if (!gPreviewRunning || !gPreviewEnabled)
                return;
            if (sequence == sentSequence)
                continue;
            const std::string& current = stream == Source1 ? gSource1Jpeg :
                                         stream == Source0 ? gPreviewSourceJpeg : gPreviewResultJpeg;
            sentSequence = sequence;
            if (current.empty())
                return;
            jpeg = current;
        }
        char partHeader[128];
        int size = snprintf(partHeader, sizeof(partHeader),
                            "--frame\r\nContent-Type: image/jpeg\r\n"
                            "Content-Length: %zu\r\n\r\n",
                            jpeg.size());
        if (!sendAll(c, partHeader, static_cast<size_t>(size)) ||
            !sendAll(c, jpeg.data(), jpeg.size()) ||
            !sendAll(c, "\r\n", 2))
            return;
    }
}

static constexpr int kControlPort = 8081;

static void controlServer(int port)
{
    platform::socketsInit();
    const socket_t sfd = socket(AF_INET, SOCK_STREAM, 0);
    if (!platform::socketValid(sfd))
    {
        std::cerr << platform::socketErrorText("control socket") << std::endl;
        return;
    }
    platform::socketSetReuseAddress(sfd);
    struct sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = INADDR_ANY;
    if (bind(sfd, (struct sockaddr*)&a, sizeof(a)) || listen(sfd, 16))
    {
        std::cerr << platform::socketErrorText("control bind/listen") << std::endl;
        return;
    }
    std::cout << "control UI: http://<ip>:" << port << "/" << std::endl;

    for (;;)
    {
        const socket_t c = accept(sfd, nullptr, nullptr);
        if (!platform::socketValid(c))
            continue;
        platform::socketSetTimeouts(c, 2000);

        std::thread([c]() {

        // читаем запрос целиком (заголовки + тело по Content-Length)
        std::string req;
        char buf[4096];
        size_t bodyStart = std::string::npos;
        long contentLen = 0;
        while (req.size() < 256 * 1024)
        {
            const long n = platform::socketRecv(c, buf, sizeof(buf));
            if (n <= 0)
                break;
            req.append(buf, n);
            if (bodyStart == std::string::npos)
            {
                size_t p = req.find("\r\n\r\n");
                if (p == std::string::npos)
                    continue;
                bodyStart = p + 4;
                size_t cl = req.find("Content-Length:");
                if (cl != std::string::npos && cl < p)
                    contentLen = atol(req.c_str() + cl + 15);
            }
            if (bodyStart != std::string::npos &&
                req.size() >= bodyStart + (size_t)contentLen)
                break;
        }

        if (gTraining && TrainingService::matches(req))
        {
            gTraining->handle(req, bodyStart, c);
            platform::socketClose(c);
            return;
        }

        char mode[64] = {0};
        bool isApply = req.compare(0, 12, "POST /apply ") == 0;
        bool isSave = req.compare(0, 13, "POST /config ") == 0;

#ifdef MTV3_BOARD
        if (req.rfind("POST /equalize-brightness ", 0) == 0)
        {
            try {
                const auto result = equalizeBrightness();
                sendReply(c, result.contains("error") ? 409 : 200, "application/json", result.dump());
            } catch (const std::exception& e) {
                std::cerr << "Brightness measurement: " << e.what() << std::endl;
                sendReply(c, 503, "application/json", R"({"error":"frames"})");
            }
            platform::socketClose(c);
            return;
        }
        if (req.rfind("GET /focus ", 0) == 0 || req.rfind("POST /focus ", 0) == 0)
        {
            try
            {
                if (req[0] == 'P')
                {
                    if (bodyStart == std::string::npos || contentLen > 1024)
                        throw std::invalid_argument("Invalid focus request");
                    const auto settings = FocusSettings::parse(
                        nlohmann::json::parse(req.substr(bodyStart, contentLen)));
                    std::lock_guard<std::mutex> lock(gLiveConfigMutex);
                    auto& general = gLiveConfig["general_params"];
                    lensFocus().configure(settings, general.value("camera_rotation", 0), true);
                    general["focus"] = settings.json();
                }
                sendResp(c, "application/json", lensFocus().status().dump());
            }
            catch (const std::exception& e)
            {
                sendReply(c, 400, "application/json", nlohmann::json{{"error", e.what()}}.dump());
            }
            platform::socketClose(c);
            return;
        }
#endif

        // Страница спрашивает, есть ли администрирование и включён ли терминал
        if (req.compare(0, 16, "GET /admin/info ") == 0)
        {
#if defined(MTV3_BOARD) || defined(RASPBERRY_CM5)
            // board нужен странице, чтобы подставить пути стандартной модели
            sendResp(c, "application/json", nlohmann::json{
                {"available", true},
#ifdef MTV3_BOARD
                {"board", "mtv3"},
#else
                {"board", "cm5"},
#endif
                {"terminal_enabled", gSystemAdmin && gSystemAdmin->terminalEnabled()}}.dump());
#else
            sendResp(c, "application/json",
                     R"({"available":false,"board":"host","terminal_enabled":false})");
#endif
            platform::socketClose(c);
            return;
        }
#if !defined(MTV3_BOARD) && !defined(RASPBERRY_CM5)
        // В хостовой сборке администрирования нет: отвечаем ошибкой, а не страницей
        if (req.compare(0, 11, "POST /admin") == 0 || req.compare(0, 11, "GET /admin/") == 0)
        {
            sendReply(c, 404, "application/json",
                      R"({"error":"system administration is available only on the module (MTV3 / CM5), not in the host build"})");
            platform::socketClose(c);
            return;
        }
#endif

#if defined(MTV3_BOARD) || defined(RASPBERRY_CM5)
        const bool isAdminPost = req.compare(0, 12, "POST /admin ") == 0;
        const bool isAdminGet = req.compare(0, 11, "GET /admin/") == 0;
        if ((isAdminPost || isAdminGet) &&
            (!gSystemAdmin || !gSystemAdmin->authorized(req)))
        {
            sendResp(c, "application/json", R"({"error":"unauthorized"})");
        }
        else if (isAdminGet)
        {
            try
            {
                if (req.compare(0, 18, "GET /admin/status ") == 0)
                    sendResp(c, "application/json", gSystemAdmin->status().dump());
                else if (req.compare(0, 21, "GET /admin/processes ") == 0)
                    sendResp(c, "application/json", gSystemAdmin->processes().dump());
                else if (req.compare(0, 19, "GET /admin/network ") == 0)
                    sendResp(c, "application/json", gSystemAdmin->network().dump());
                else
                    sendResp(c, "application/json", R"({"error":"unknown view"})");
            }
            catch (const std::exception& error)
            {
                sendResp(c, "application/json", nlohmann::json{{"error", error.what()}}.dump());
            }
        }
        else if (isAdminPost && bodyStart != std::string::npos)
        {
            try
            {
                const auto body = nlohmann::json::parse(req.substr(bodyStart));
                const std::string operation = body.at("op").get<std::string>();
                if (operation == "files")
                    sendResp(c, "application/json",
                             gSystemAdmin->listFiles(body.value("path", ".")).dump());
                else if (operation == "read_file")
                    sendResp(c, "application/json", nlohmann::json{{"content",
                        gSystemAdmin->readFile(body.at("path").get<std::string>())}}.dump());
                else if (operation == "write_file")
                {
                    gSystemAdmin->writeFile(body.at("path").get<std::string>(),
                                            body.at("content").get<std::string>());
                    sendResp(c, "application/json", R"({"status":"ok"})");
                }
                else if (operation == "process")
                    sendResp(c, "application/json", nlohmann::json{{"status",
                        gSystemAdmin->processAction(body.at("pid").get<int>(),
                                                    body.at("action").get<std::string>())}}.dump());
                else if (operation == "network")
                    sendResp(c, "application/json", nlohmann::json{{"output",
                        gSystemAdmin->configureNetwork(body)}}.dump());
                else if (operation == "terminal")
                    sendResp(c, "application/json", nlohmann::json{{"output",
                        gSystemAdmin->execute(body.at("command").get<std::string>())}}.dump());
                else
                    sendResp(c, "application/json", R"({"error":"unknown operation"})");
            }
            catch (const std::exception& error)
            {
                sendResp(c, "application/json", nlohmann::json{{"error", error.what()}}.dump());
            }
        }
        else
#endif
        if ((isApply || isSave) && bodyStart != std::string::npos)
        {
            try
            {
                nlohmann::json j = nlohmann::json::parse(req.substr(bodyStart));
#if defined(MTV3_BOARD) || defined(RASPBERRY_CM5)
                if (gSystemAdmin && !gSystemAdmin->permitsConfiguration(j) &&
                    !gSystemAdmin->authorized(req))
                {
                    sendResp(c, "application/json",
                             R"({"error":"admin token is required to change system_admin"})");
                    platform::socketClose(c);
                    return;
                }
#endif
                std::string err = gApply ? gApply(j) : "";   // сначала проверка боем
                if (!err.empty())
                {
                    sendResp(c, "text/plain", "не применилось: " + err + "\n");
                }
                else if (isApply)
                {
                    // только в память: перезапуск вернёт сохранённый конфиг
                    sendResp(c, "text/plain",
                             "применено (до перезапуска)\n");
                }
                else
                {
                    std::string se = saveConfigAtomic(j);
                    sendResp(c, "text/plain", se.empty()
                        ? "сохранено в " + gConfigPath + " (действует после перезапуска)\n"
                        : "применено, но НЕ сохранено: " + se + "\n");
                }
            }
            catch (const std::exception& e)
            {
                sendResp(c, "text/plain",
                         std::string("невалидный json: ") + e.what() + "\n");
            }
        }
        else if (sscanf(req.c_str(), "GET /mode/%63[a-z_]", mode) == 1 && mode[0])
        {
            // смена режима — сразу постоянная (сохраняется в файл); основа —
            // действующая конфигурация, чтобы не терять применённое без «Сохранить»
            try
            {
                nlohmann::json j = liveConfigOrFile();
                j["general_params"]["processing_mode"] = mode;
                std::string err = gApply ? gApply(j) : "";
                if (!err.empty())
                    sendResp(c, "text/plain", "не применилось: " + err + "\n");
                else
                {
                    std::string se = saveConfigAtomic(j);
                    sendResp(c, "text/plain", std::string("mode=") + mode +
                             (se.empty() ? " (сохранено)\n"
                                         : " (НЕ сохранено: " + se + ")\n"));
                }
            }
            catch (const std::exception& e)
            {
                sendResp(c, "text/plain",
                         std::string("error: ") + e.what() + "\n");
            }
        }
        else if (req.compare(0, 12, "GET /revert ") == 0)
        {
            // откат к сохранённому на диске
            try
            {
                std::ifstream f(gConfigPath);
                nlohmann::json j;
                f >> j;
                std::string err = gApply ? gApply(j) : "";
                sendResp(c, "text/plain", err.empty()
                    ? "восстановлен сохранённый конфиг\n" : "ошибка: " + err + "\n");
            }
            catch (const std::exception& e)
            {
                sendResp(c, "text/plain", std::string("error: ") + e.what() + "\n");
            }
        }
        else if (req.compare(0, 17, "GET /preview.mjpg") == 0)
        {
            sendMjpegStream(c, Result);
        }
        else if (req.compare(0, 16, "GET /source.mjpg") == 0)
        {
            sendMjpegStream(c, Source0);
        }
#ifdef MTV3_BOARD
        else if (startsWith(req, "GET /source1.mjpg"))
        {
            sendMjpegStream(c, Source1);
        }
        else if (startsWith(req, "GET /stereo.jpg "))
        {
            std::string jpg;
            try { jpg = stereoSnapshot(); }
            catch (const cv::Exception& e) { std::cerr << e.what() << std::endl; }
            if (jpg.empty()) sendReply(c, 503, "text/plain", "Stereo pair unavailable");
            else sendReply(c, 200, "image/jpeg", jpg, "Cache-Control: no-store\r\n");
        }
#endif
        else if (req.compare(0, 16, "GET /preview.jpg") == 0)
        {
            std::string jpeg;
            if (getPreviewJpeg(false, jpeg))
                sendResp(c, "image/jpeg", jpeg);
            else
                sendResp(c, "text/plain", "preview is not ready\n");
        }
        else if (req.compare(0, 15, "GET /source.jpg") == 0)
        {
            std::string jpeg;
            if (getPreviewJpeg(true, jpeg))
                sendResp(c, "image/jpeg", jpeg);
            else
                sendResp(c, "text/plain", "source is not ready\n");
        }
        else if (startsWith(req, "GET /uart/rx-log ") ||
                 startsWith(req, "GET /uart/tx-log "))
        {
            const auto snapshot = startsWith(req, "GET /uart/tx-log ")
                ? UartTxLog::instance().snapshot() : UartRxLog::instance().snapshot();
            nlohmann::json entries = nlohmann::json::array();
            for (const auto& entry : snapshot.entries)
                entries.push_back({{"sequence", entry.sequence}, {"time_ms", entry.timeMs},
                    {"kind", entry.kind}, {"detail", entry.detail}, {"hex", entry.hex}});
            nlohmann::json body = {{"state", snapshot.state}, {"device", snapshot.device},
                {"bytes", snapshot.bytes}, {"packets", snapshot.packets},
                {"counters", snapshot.counters}, {"last_error", snapshot.lastError},
                {"entries", entries}};
            // байты из UART не обязаны быть UTF-8 (detail/hex — ASCII, но на всякий случай)
            sendResp(c, "application/json",
                     body.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
        }
        else if (startsWith(req, "GET /dev/tests ") || startsWith(req, "POST /dev/tests/run "))
        {
#if defined(MTV3_BOARD) || defined(RASPBERRY_CM5)
            if (!gSystemAdmin || !gSystemAdmin->authorized(req))
            {
                sendReply(c, 401, "application/json",
                          "{\"error\":\"admin token is required for developer tests\"}");
                platform::socketClose(c);
                return;
            }
#endif
            if (startsWith(req, "GET /dev/tests "))
                sendResp(c, "application/json", self_test::list().dump());
            else
            {
                try
                {
                    const nlohmann::json request = bodyStart != std::string::npos &&
                        req.size() > bodyStart
                        ? nlohmann::json::parse(req.substr(bodyStart)) : nlohmann::json::object();
                    self_test::Context context;
                    context.httpPort = kControlPort;
                    context.allowHardware = request.value("allow_hardware", false);
                    context.uartPort = [] {
                        const auto transports = currentTransports();
                        if (!transports)
                            return self_test::UartPort{};
                        const auto port = transports->uartPort();
                        return self_test::UartPort{port.device, port.protocol, port.baud};
                    };
                    {
                        std::lock_guard<std::mutex> lock(gTransportsMutex);
                        context.config = {{"transports", gTransportsSection}};
                    }
                    sendResp(c, "application/json", self_test::run(
                        request.value("ids", std::vector<std::string>{}), context).dump());
                }
                catch (const std::exception& e)
                {
                    sendReply(c, 400, "application/json",
                              nlohmann::json{{"error", e.what()}}.dump());
                }
            }
        }
        else if (req.compare(0, 16, "GET /blobs.json ") == 0 ||
                 req.compare(0, 16, "GET /blobs.json?") == 0)
        {
            // Что детектор blobs видит на последнем кадре и почему связанный
            // объект не собран; null, пока снимка нет или режим другой.
            sendResp(c, "application/json",
                     (gDiagnostics ? gDiagnostics() : nlohmann::json(nullptr)).dump());
        }
        else if (req.compare(0, 12, "GET /config ") == 0)
        {
            // Форма показывает конфигурацию, с которой работает конвейер (после
            // «Применить» она отличается от файла), в порядке ключей файла.
            nlohmann::json live;
            {
                std::lock_guard<std::mutex> lock(gLiveConfigMutex);
                live = gLiveConfig;
            }
            std::ifstream f(gConfigPath);
            if (live.is_object())
            {
                nlohmann::ordered_json reference;
                if (f)
                    reference = nlohmann::ordered_json::parse(f, nullptr, false);
                sendResp(c, "application/json", preserveKeyOrder(reference, live).dump(2));
            }
            else
            {
                std::stringstream ss;
                ss << f.rdbuf();
                sendResp(c, "application/json", ss.str());
            }
        }
        else if (req.compare(0, 6, "GET / ") == 0 || req.compare(0, 6, "GET /?") == 0 ||
                 req.compare(0, 16, "GET /index.html") == 0)
        {
            sendResp(c, "text/html; charset=utf-8", kPage);
        }
        else
        {
            // Неизвестный адрес или метод: раньше сюда попадала вся страница,
            // и ошибка в запросе выглядела как «в ответ пришёл HTML».
            sendReply(c, 404, "application/json", R"({"error":"unknown request"})");
        }
        platform::socketClose(c);
        }).detach();
    }
}
#endif // MTV3_BOARD || RASPBERRY_CM5

int main(int argc, char** argv)
{
#ifdef __GLIBC__
    // Буферы кадра (2-3 МБ) glibc по умолчанию берёт через mmap и возвращает ядру
    // при каждом освобождении: на каждый кадр это несколько mmap/munmap и тысячи
    // page fault с обнулением страниц. Поднять порог mmap нельзя (в 32-битной
    // glibc максимум 512 КБ), поэтому mmap для malloc выключен, арена одна
    // (куча потоковой арены ограничена 1 МБ), а вершина кучи не усекается:
    // большие блоки остаются в куче и переиспользуются.
    mallopt(M_ARENA_MAX, 1);
    mallopt(M_MMAP_MAX, 0);
    mallopt(M_TRIM_THRESHOLD, 256 * 1024 * 1024);
#endif
    // --dump N [--dump-dir D]: каждые N кадров сохранять D/last.jpg (результат)
    // и D/last_src.jpg (исходник); файлы перезаписываются — tmpfs не растёт
    // --config P: путь к config.json (по умолчанию ./config.json)
    int dumpEvery = 0;
    int cameraDevice = 0;
    int cameraWidth = 640;
    int cameraHeight = 480;
    int cameraFps = 15;
    bool cameraMjpeg = false;
    std::error_code tempError;
    std::string dumpDir = std::filesystem::temp_directory_path(tempError).string();
    if (tempError || dumpDir.empty())
        dumpDir = "/tmp";
    for (int i = 1; i < argc; ++i)
    {
        if (!strcmp(argv[i], "--dump") && i + 1 < argc)
            dumpEvery = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--dump-dir") && i + 1 < argc)
            dumpDir = argv[++i];
        else if (!strcmp(argv[i], "--config") && i + 1 < argc)
            gConfigPath = argv[++i];
        else if (!strcmp(argv[i], "--camera") && i + 1 < argc)
            cameraDevice = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--camera-width") && i + 1 < argc)
            cameraWidth = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--camera-height") && i + 1 < argc)
            cameraHeight = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--camera-fps") && i + 1 < argc)
            cameraFps = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--camera-mjpeg"))
            cameraMjpeg = true;
    }

    // 1. Конфиг
    if (dumpEvery > 0)
    {
        std::error_code error;
        std::filesystem::create_directories(dumpDir, error);
        if (error)
        {
            std::cerr << "Failed to create dump directory: " << dumpDir
                      << ": " << error.message() << std::endl;
            return -1;
        }
    }

    ConfigReader reader;
    if (!reader.loadFromFile(gConfigPath))
    {
        std::cerr << "Failed to open config file: " << gConfigPath << std::endl;
        return -1;
    }
#if defined(MTV3_BOARD) || defined(RASPBERRY_CM5) || defined(HOST_WEB_UI)
    configurePreview(reader.getRawConfig());
#endif

    // 2-3. Процессор (фабрика внутри менеджера)
    ProcessingManager manager(runtimeConfig(reader.getRawConfig()));

    // 4. Источник кадров
#ifdef MTV3_BOARD
    ShmSource source;                    // ждёт /dev/shm/mtv3cam до 5 с
    if (!source.isOpened())
    {
        std::cerr << "Failed to open /dev/shm/mtv3cam (daemon not running?)" << std::endl;
        return -1;
    }
    std::cout << "shm source: " << source.width() << "x" << source.height() << std::endl;
#elif defined(HOST_WEB_UI)
#ifdef HOST_CAMERA_SOURCE
    CameraSource source(cameraDevice, kDefaultCameraBackend, cameraWidth, cameraHeight,
                        cameraFps, cameraMjpeg);
    if (!source.isOpened())
    {
        std::cerr << "Failed to open host camera " << cameraDevice << std::endl;
        return -1;
    }
    std::cout << "host UI source: camera " << cameraDevice << " requested "
              << cameraWidth << 'x' << cameraHeight << '@' << cameraFps
              << (cameraMjpeg ? " MJPEG" : " default format") << std::endl;
#else
    SyntheticSource source;
    std::cout << "host UI source: synthetic 640x480 @ 30 FPS" << std::endl;
#endif
#else
    CameraSource source(cameraDevice);
    if (!source.isOpened())
    {
        std::cerr << "Failed to open video source" << std::endl;
        return -1;
    }
#endif

    // 5. Sink
#if defined(MTV3_BOARD) || defined(RASPBERRY_CM5) || defined(HOST_WEB_UI)
    // headless: fps раз в 100 кадров; сюда же встанет отправка metadata наружу
    auto t0 = std::chrono::steady_clock::now();
    long frames = 0;
    double currentFps = 0.0;
    Pipeline pipeline(source, manager, [&](const ProcessedItem& item) {
        ++frames;
        updatePreview(item.frame, item.result);
        if (gTraining)
            gTraining->onFrame(item.frame);
        if (!item.metadata.empty() && frames % 10 == 0)
        {
            std::cout << "det f" << frames << ":";
            constexpr size_t kMaxLoggedObjects = 20;
            size_t loggedObjects = 0;
            for (const auto& m : item.metadata)
            {
                if (loggedObjects++ >= kMaxLoggedObjects)
                    break;
                std::cout << " id=" << m.id
                          << "(" << (int)m.center.x << "," << (int)m.center.y << ")";
            }
            if (item.metadata.size() > kMaxLoggedObjects)
                std::cout << " ... +" << item.metadata.size() - kMaxLoggedObjects;
            std::cout << std::endl;
        }
        if (dumpEvery && frames % dumpEvery == 0)
        {
            cv::imwrite(dumpDir + "/last.jpg", item.result);
            cv::imwrite(dumpDir + "/last_src.jpg", item.frame);
        }
#if defined(MTV3_BOARD) || defined(RASPBERRY_CM5) || defined(HOST_WEB_UI)
        if (const auto transports = currentTransports())
        {
            VisionFrame transportFrame;
            transportFrame.frameId = item.frameId;
            transportFrame.timestampMs = item.timestampMs;
            transportFrame.imageWidth = static_cast<uint16_t>(item.frame.cols);
            transportFrame.imageHeight = static_cast<uint16_t>(item.frame.rows);
            transportFrame.detectorType = manager.processingType();
            transportFrame.inferenceUs = item.inferenceUs;
            transportFrame.fps = static_cast<float>(currentFps);
            transportFrame.objects = item.metadata;
            transports->publish(transportFrame, item.result);
        }
#endif
        if (frames % 100 == 0)
        {
            auto now = std::chrono::steady_clock::now();
            double dt = std::chrono::duration<double>(now - t0).count();
            currentFps = 100.0 / dt;
            std::cout << "fps=" << currentFps
                      << " frames=" << frames
                      << " objects=" << item.metadata.size() << std::endl;
            t0 = now;
        }
        return true;
    });
#else
    // TEST CODE: показ + запись до/после в combined.avi
    cv::VideoWriter writer;
    double fps = source.fps();
    Pipeline pipeline(source, manager, [&](const ProcessedItem& item) {
        cv::Mat combined;
        cv::hconcat(item.frame, item.result, combined);
        if (!writer.isOpened())
            writer.open("combined.avi",
                        cv::VideoWriter::fourcc('M', 'J', 'P', 'G'),
                        fps, combined.size());
        writer.write(combined);
        cv::imshow("Result", combined);
        return cv::waitKey(1) != 27;     // ESC — остановка
    });
#endif

#if defined(MTV3_BOARD) || defined(RASPBERRY_CM5) || defined(HOST_WEB_UI)
    {
        // конвейер запущен с конфигом из файла; дальше его меняет только gApply
        std::lock_guard<std::mutex> lock(gLiveConfigMutex);
        gLiveConfig = reader.getRawConfig();
#ifdef MTV3_BOARD
        const auto& general = gLiveConfig.at("general_params");
        gCamera1Correction = secondaryCorrection(general);
        mtv3::PendingControls(general).publish();
        lensFocus().configure(FocusSettings::parse(general.value("focus", nlohmann::json::object())),
                              general.value("camera_rotation", 0));
#endif
    }
    gDiagnostics = [&manager] { return manager.diagnostics(); };
    // применение конфига из веб-интерфейса (проверка боем: ошибка -> текст,
    // старый анализатор остаётся живым)
    gApply = [&manager](const nlohmann::json& j) -> std::string {
        try
        {
#ifdef MTV3_BOARD
            const auto& general = j.at("general_params");
            const auto focus = FocusSettings::parse(general.value("focus", nlohmann::json::object()));
            auto correction = secondaryCorrection(general);
            mtv3::PendingControls controls(general);
            static std::mutex applyMutex;
            std::lock_guard<std::mutex> serial(applyMutex);
#endif
            manager.reconfigure(runtimeConfig(j));
            {
                std::lock_guard<std::mutex> lock(gLiveConfigMutex);
#ifdef MTV3_BOARD
                controls.publish();
                {
                    std::lock_guard<std::mutex> previewLock(gPreviewMutex);
                    gCamera1Correction = std::move(correction);
                }
#endif
                gLiveConfig = j;
#ifdef MTV3_BOARD
                lensFocus().configure(focus, general.value("camera_rotation", 0));
#endif
            }
            configurePreview(j);
#if defined(MTV3_BOARD) || defined(RASPBERRY_CM5)
            gSystemAdmin = std::make_unique<SystemAdmin>(j);
#endif
            requestTransportReload(j);
            return "";
        }
        catch (const std::exception& e)
        {
            return e.what();
        }
    };

#if defined(MTV3_BOARD) || defined(RASPBERRY_CM5) || defined(HOST_WEB_UI)
#if defined(MTV3_BOARD) || defined(RASPBERRY_CM5)
    gSystemAdmin = std::make_unique<SystemAdmin>(reader.getRawConfig());
#endif
    const TransportManager::DetectorCallback detectorCallback = [](uint8_t detectorCode) -> bool {
            const char* mode = nullptr;
            switch (detectorCode)
            {
                case 0x00: mode = "off"; break;
                case 0x01: mode = "object_detection"; break;
                case 0x02: mode = "aruco_detection"; break;
                case 0x03: mode = "blob_detection"; break;
                case 0x04: mode = "line_detection"; break;
                case 0x05: mode = "circle_detection"; break;
                default: return false;
            }
            try
            {
                nlohmann::json config = liveConfigOrFile();
                config["general_params"]["processing_mode"] = mode;
                const std::string error = gApply ? gApply(config) : "not ready";
                return error.empty() && saveConfigAtomic(config).empty();
            }
            catch (...)
            {
                return false;
            }
        };
    {
        std::lock_guard<std::mutex> lock(gTransportsMutex);
        gTransportsSection = reader.getRawConfig().value("transports", nlohmann::json::object());
    }
    auto initialTransports = std::make_shared<TransportManager>(
        reader.getRawConfig(), detectorCallback);
    {
        std::lock_guard<std::mutex> lock(gTransportsMutex);
        gTransports = std::move(initialTransports);
    }
#endif

    // Режим обучения: запись кадров, датасеты, запуск обучения, развёртывание
    try
    {
#if defined(MTV3_BOARD)
        const char* board = "mtv3";
#elif defined(RASPBERRY_CM5)
        const char* board = "cm5";
#else
        const char* board = "host";
#endif
        gTraining = std::make_unique<TrainingService>(
            reader.getRawConfig(), gConfigPath, board,
            [](const std::function<void(nlohmann::json&)>& edit) -> std::string {
                try
                {
                    nlohmann::json config = liveConfigOrFile();
                    edit(config);
                    const std::string error = gApply ? gApply(config) : "not ready";
                    return error.empty() ? saveConfigAtomic(config) : error;
                }
                catch (const std::exception& error)
                {
                    return error.what();
                }
            },
            [] {
                std::lock_guard<std::mutex> lock(gLiveConfigMutex);
                return gLiveConfig;
            });
    }
    catch (const std::exception& error)
    {
        std::cerr << "training UI disabled: " << error.what() << std::endl;
    }

    // Вахтёр: правка config.json руками/по сети применяется без рестарта
    std::atomic<bool> ctlRun{true};
    std::thread watcher([&] {
        int64_t last = cfgMtime(gConfigPath);
        while (ctlRun)
        {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            const int64_t m = cfgMtime(gConfigPath);
            if (m == 0 || m == last)
                continue;
            last = m;
            if (m == gOwnSaveMtime.load())
                continue;                       // сохранил сам сервер — уже применено
            ConfigReader r2;
            if (!r2.loadFromFile(gConfigPath))
                continue;
            try
            {
                const std::string error = gApply ? gApply(r2.getRawConfig())
                                                 : "apply handler is not ready";
                if (!error.empty())
                    throw std::runtime_error(error);
                std::cout << "config reloaded" << std::endl;
            }
            catch (const std::exception& e)
            {
                std::cerr << "reconfig failed (старый анализатор оставлен): "
                          << e.what() << std::endl;
            }
        }
    });
    // Пересоздание транспортов после смены секции transports
    std::thread transportSupervisor([&] {
        std::unique_lock<std::mutex> lock(gTransportsMutex);
        while (ctlRun)
        {
            gTransportsChanged.wait_for(lock, std::chrono::seconds(1),
                                        [] { return gTransportsReloadPending; });
            if (!gTransportsReloadPending)
                continue;
            const nlohmann::json config = gTransportsPending;
            gTransportsReloadPending = false;
            std::shared_ptr<TransportManager> old = std::move(gTransports);
            gTransports.reset();
            lock.unlock();
            // кадр может ещё публиковаться: порт закрывается только после него,
            // иначе новый транспорт не откроет занятый порт
            while (old && old.use_count() > 1)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            old.reset();
            auto fresh = std::make_shared<TransportManager>(config, detectorCallback);
            std::cout << "transports restarted after config change" << std::endl;
            UartTxLog::instance().event("INFO", "Transports restarted after a config change");
            UartRxLog::instance().event("INFO", "Transports restarted after a config change");
            lock.lock();
            // пришёл ещё более новый конфиг — цикл сразу пересоздаст снова;
            // уничтожать здесь под mutex нельзя: поток DXL в gApply ждёт его
            gTransports = std::move(fresh);
        }
    });
    startPreviewEncoder();
    std::thread control(controlServer, kControlPort);
    control.detach();
#endif

    // 6. Запуск (блокируется до остановки)
    pipeline.start();

#if defined(MTV3_BOARD) || defined(RASPBERRY_CM5) || defined(HOST_WEB_UI)
    ctlRun = false;
    watcher.join();
    transportSupervisor.join();
    std::shared_ptr<TransportManager> lastTransports;
    {
        std::lock_guard<std::mutex> lock(gTransportsMutex);
        lastTransports = std::move(gTransports);
    }
    lastTransports.reset();         // вне mutex: см. transportSupervisor
    stopPreviewEncoder();
    gTraining.reset();
#endif

    source.release();
#if !defined(MTV3_BOARD) && !defined(RASPBERRY_CM5) && !defined(HOST_WEB_UI)
    cv::destroyAllWindows();
#endif
    return 0;
}
