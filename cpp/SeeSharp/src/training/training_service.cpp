#include "training/training_service.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iostream>
#include <sstream>

#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <opencv2/imgcodecs.hpp>
#ifndef MTV3_BOARD
#include <opencv2/dnn.hpp>
#endif

#include "training/http_client.hpp"
#include "training_page.inc"             // kTrainingPage: web/training.html (CMake)

namespace fs = std::filesystem;
using nlohmann::json;

namespace
{
constexpr size_t kRecordQueueMax = 4;
constexpr uintmax_t kMinFreeBytes = 48ull * 1024 * 1024;
constexpr char kApiPrefix[] = "/train/api/";

bool sendAll(int socketFd, const char* data, size_t size)
{
    while (size > 0)
    {
        const ssize_t sent = send(socketFd, data, size, MSG_NOSIGNAL);
        if (sent < 0 && errno == EINTR)
            continue;
        if (sent <= 0)
            return false;
        data += sent;
        size -= static_cast<size_t>(sent);
    }
    return true;
}

std::string responseHead(int status, const std::string& type, uint64_t length,
                         const std::string& extraHeaders)
{
    const char* reason = status == 200 ? "OK" : status == 400 ? "Bad Request"
                       : status == 404 ? "Not Found" : status == 409 ? "Conflict"
                       : "Error";
    return "HTTP/1.0 " + std::to_string(status) + " " + reason +
           "\r\nContent-Type: " + type +
           "\r\nContent-Length: " + std::to_string(length) +
           "\r\nConnection: close\r\n" + extraHeaders + "\r\n";
}

void reply(int client, int status, const std::string& type, const std::string& body,
           const std::string& extraHeaders = "Cache-Control: no-store\r\n")
{
    const std::string head = responseHead(status, type, body.size(), extraHeaders);
    if (sendAll(client, head.data(), head.size()))
        sendAll(client, body.data(), body.size());
}

/// Журнал python может оборваться посреди UTF-8 символа — заменяем, не падаем
std::string dump(const json& value)
{
    return value.dump(-1, ' ', false, json::error_handler_t::replace);
}

void replyJson(int client, const json& value, int status = 200)
{
    reply(client, status, "application/json", dump(value));
}

void sendFile(int client, const fs::path& path, const std::string& type,
              const std::string& extraHeaders)
{
    std::ifstream input(path, std::ios::binary);
    std::error_code error;
    const uintmax_t size = fs::file_size(path, error);
    if (!input || error)
        throw ApiError(404, "файл не найден");
    const std::string head = responseHead(200, type, size, extraHeaders);
    if (!sendAll(client, head.data(), head.size()))
        return;
    char buffer[32768];
    while (input.read(buffer, sizeof(buffer)) || input.gcount() > 0)
        if (!sendAll(client, buffer, static_cast<size_t>(input.gcount())))
            return;
}

std::string urlDecode(const std::string& text)
{
    std::string decoded;
    for (size_t i = 0; i < text.size(); ++i)
    {
        if (text[i] == '%' && i + 2 < text.size() &&
            std::isxdigit(static_cast<unsigned char>(text[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(text[i + 2])))
        {
            decoded.push_back(static_cast<char>(std::stoi(text.substr(i + 1, 2), nullptr, 16)));
            i += 2;
        }
        else
            decoded.push_back(text[i] == '+' ? ' ' : text[i]);
    }
    return decoded;
}

std::vector<std::string> split(const std::string& text, char separator)
{
    std::vector<std::string> parts;
    std::string part;
    std::istringstream stream(text);
    while (std::getline(stream, part, separator))
        if (!part.empty())
            parts.push_back(part);
    return parts;
}

std::string fileTail(const fs::path& path, std::streamoff bytes)
{
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input)
        return {};
    const std::streamoff size = input.tellg();
    input.seekg(std::max<std::streamoff>(0, size - bytes));
    std::string text((std::istreambuf_iterator<char>(input)),
                     std::istreambuf_iterator<char>());
    return text;
}

void writeText(const fs::path& path, const std::string& text)
{
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << text;
}

long long unixTime()
{
    return static_cast<long long>(std::time(nullptr));
}

bool terminalState(const std::string& state)
{
    return state == "done" || state == "failed" || state == "canceled";
}

std::string trimSlash(std::string url)
{
    while (!url.empty() && url.back() == '/')
        url.pop_back();
    return url;
}

/// Каталог моделей, которые умеет обучать train_dataset.py. Детекторы и
/// сегментация — веса Ultralytics с одинаковым форматом выхода (его разбирает
/// YoloProcessor); классификаторы — простая CNN и сети torchvision.
/// npu — сеть из операций, которые конвертирует RKNN Toolkit 1.x (MTV3).
struct ModelEntry
{
    const char* id;
    const char* title;
    const char* family;
    bool detect, segment, classify, npu;
};
const ModelEntry kModels[] = {
    {"yolo11n.pt", "YOLO11 n — самая быстрая", "YOLO11", true, true, false, true},
    {"yolo11s.pt", "YOLO11 s", "YOLO11", true, true, false, true},
    {"yolo11m.pt", "YOLO11 m — точнее, медленнее", "YOLO11", true, true, false, true},
    {"yolov8n.pt", "YOLOv8 n", "YOLOv8", true, true, false, true},
    {"yolov8s.pt", "YOLOv8 s", "YOLOv8", true, true, false, true},
    {"yolov8m.pt", "YOLOv8 m", "YOLOv8", true, true, false, true},
    {"yolov5nu.pt", "YOLOv5u n", "YOLOv5u", true, false, false, true},
    {"yolov5su.pt", "YOLOv5u s", "YOLOv5u", true, false, false, true},
    {"yolov9t.pt", "YOLOv9 t", "YOLOv9", true, false, false, true},
    {"yolov9s.pt", "YOLOv9 s", "YOLOv9", true, false, false, true},
    {"yolo12n.pt", "YOLO12 n (attention)", "YOLO12", true, false, false, false},
    {"yolo12s.pt", "YOLO12 s (attention)", "YOLO12", true, false, false, false},
    {"mobilenet_v3_small", "MobileNetV3 Small — быстрая", "MobileNet", false, false, true, false},
    {"mobilenet_v2", "MobileNetV2", "MobileNet", false, false, true, true},
    {"resnet18", "ResNet-18 — точнее, медленнее", "ResNet", false, false, true, true},
    {"efficientnet_b0", "EfficientNet-B0", "EfficientNet", false, false, true, false},
    {"squeezenet1_1", "SqueezeNet 1.1", "SqueezeNet", false, false, true, true},
    {"shufflenet_v2_x1_0", "ShuffleNetV2 1.0", "ShuffleNet", false, false, true, false},
    {"simple_cnn", "Простая CNN (30 тыс. параметров, без предобучения)", "CNN", false, false,
     true, true},
};

const ModelEntry* findModel(const std::string& id)
{
    for (const ModelEntry& entry : kModels)
        if (id == entry.id)
            return &entry;
    return nullptr;
}

json modelCatalog()
{
    json list = json::array();
    for (const ModelEntry& entry : kModels)
    {
        json tasks = json::array();
        if (entry.detect) tasks.push_back("detect");
        if (entry.segment) tasks.push_back("segment");
        if (entry.classify) tasks.push_back("classify");
        list.push_back({{"id", entry.id}, {"title", entry.title}, {"family", entry.family},
                        {"tasks", tasks}, {"npu", entry.npu}});
    }
    return list;
}

/// Пробный прогон модели до правки конфига: модель, которая загружается, но
/// падает на первом кадре, уронила бы конвейер уже с сохранённым конфигом.
std::string validateOnnx(const fs::path& model, int imageSize, int classCount,
                         const std::string& task)
{
#ifdef MTV3_BOARD
    (void)model; (void)imageSize; (void)classCount; (void)task;
    return {};                           // на модуле работает RKNN, не cv::dnn
#else
    const bool segmentation = task == "segment";
    try
    {
        cv::dnn::Net net = cv::dnn::readNetFromONNX(model.string());
        const cv::Mat blank(imageSize, imageSize, CV_8UC3, cv::Scalar(114, 114, 114));
        net.setInput(cv::dnn::blobFromImage(blank, 1.0 / 255.0, {imageSize, imageSize},
                                            cv::Scalar(), true, false));
        std::vector<cv::Mat> outputs;
        net.forward(outputs, net.getUnconnectedOutLayersNames());
        if (task == "classify")
        {
            if (outputs.size() != 1)
                return "у классификатора должен быть один выход";
            if (static_cast<int>(outputs[0].total()) != classCount)
                return "модель выдаёт классов: " + std::to_string(outputs[0].total()) +
                       ", а в датасете: " + std::to_string(classCount);
            return {};
        }
        cv::Mat output;
        int maskCount = 0;               // YOLO-seg: второй выход [1, K, h, w]
        for (const cv::Mat& tensor : outputs)
        {
            if (tensor.dims == 3 && output.empty())
                output = tensor;
            else if (tensor.dims == 4)
                maskCount = tensor.size[1];
        }
        if (output.empty())
            return "ожидался выходной тензор вида [1, 4+классы, N]";
        if (segmentation != (maskCount > 0))
            return segmentation ? "это модель детекции, а запуск — сегментация"
                                : "это модель сегментации, а запуск — детекция";
        const int classes = std::min(output.size[1], output.size[2]) - 4 - maskCount;
        if (classes != classCount)
            return "модель выдаёт классов: " + std::to_string(classes) +
                   ", а в датасете: " + std::to_string(classCount);
        return {};
    }
    catch (const cv::Exception& error)
    {
        return std::string("OpenCV DNN не может выполнить модель: ") + error.what();
    }
#endif
}

/// Сообщение об ошибке из ответа сервера обучения
std::string remoteError(const HttpResult& result)
{
    if (!result.error.empty())
        return result.error;
    const json body = json::parse(result.body, nullptr, false);
    if (body.is_object() && body.contains("error") && body["error"].is_string())
        return body["error"].get<std::string>();
    return "HTTP " + std::to_string(result.status);
}
} // namespace

TrainingService::TrainingService(const json& config, std::string configPath,
                                 std::string board, ConfigEditor editConfig,
                                 ConfigSource liveConfig)
    : store_([&] {
          std::error_code error;
          fs::path directory = fs::absolute(configPath, error).parent_path();
          fs::path root = config.value("training", json::object())
                              .value("datasets_root", "datasets");
          return (root.is_absolute() ? root : directory / root).lexically_normal();
      }()),
      configPath_(std::move(configPath)),
      board_(std::move(board)),
      editConfig_(std::move(editConfig)),
      liveConfig_(std::move(liveConfig))
{
    std::error_code error;
    configDirectory_ = fs::absolute(configPath_, error).parent_path();
    writerThread_ = std::thread(&TrainingService::writerLoop, this);
    recoverJobs();
    std::cout << "training UI: http://<ip>:8081/train (datasets: "
              << store_.root().string() << ")" << std::endl;
}

TrainingService::~TrainingService()
{
    stopping_ = true;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (active_)
            active_->cancel = true;
    }
    if (jobThread_.joinable())
        jobThread_.join();
    {
        std::lock_guard<std::mutex> lock(recordMutex_);
        writerRunning_ = false;
        recording_ = false;
    }
    recordReady_.notify_all();
    if (writerThread_.joinable())
        writerThread_.join();
}

// ---------------------------------------------------------------- запись

void TrainingService::onFrame(const cv::Mat& frame)
{
    if (!recording_.load(std::memory_order_relaxed) || frame.empty())
        return;
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(recordMutex_);
    if (!recording_ || now < record_.next || recordQueue_.size() >= kRecordQueueMax)
        return;
    const auto interval = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<double>(1.0 / record_.fps));
    record_.next = std::max(record_.next + interval, now);
    char name[48];
    std::snprintf(name, sizeof(name), "%s_%05d.jpg", record_.batch.c_str(), ++record_.queued);
    recordQueue_.emplace_back(store_.root() / record_.project / "images" / name,
                              frame.clone());
    if (record_.queued >= record_.maxFrames)
        recording_ = false;              // лимит: дописываем очередь и стоп
    recordReady_.notify_one();
}

void TrainingService::writerLoop()
{
    for (;;)
    {
        std::pair<fs::path, cv::Mat> item;
        {
            std::unique_lock<std::mutex> lock(recordMutex_);
            recordReady_.wait(lock, [&] { return !writerRunning_ || !recordQueue_.empty(); });
            if (recordQueue_.empty())
                return;
            item = std::move(recordQueue_.front());
            recordQueue_.pop_front();
        }
        std::string failure;
        try
        {
            if (!cv::imwrite(item.first.string(), item.second,
                             {cv::IMWRITE_JPEG_QUALITY, 92}))
                failure = "ошибка записи кадра";
        }
        catch (const cv::Exception& error)
        {
            failure = error.what();
        }
        std::error_code error;
        const auto space = fs::space(store_.root(), error);
        if (failure.empty() && !error && space.available < kMinFreeBytes)
            failure = "запись остановлена: заканчивается место на диске";

        std::lock_guard<std::mutex> lock(recordMutex_);
        if (!fs::exists(item.first, error))
            failure = failure.empty() ? "ошибка записи кадра" : failure;
        else
            ++record_.saved;
        if (!failure.empty())
        {
            record_.message = failure;
            recording_ = false;
            recordQueue_.clear();
        }
        if (!recording_ && recordQueue_.empty())
            record_.active = false;
    }
}

json TrainingService::recordingJson() const
{
    return {{"active", record_.active},
            {"project", record_.project},
            {"batch", record_.batch},
            {"fps", record_.fps},
            {"max_frames", record_.maxFrames},
            {"saved", record_.saved},
            {"message", record_.message}};
}

json TrainingService::record(const std::string& project, const json& body)
{
    const std::string action = body.value("action", "");
    if (action == "start" || action == "snapshot")
    {
        store_.projectDir(project);
        std::lock_guard<std::mutex> lock(recordMutex_);
        if (record_.active)
            throw ApiError(409, "запись уже идёт");
        std::error_code error;
        const auto space = fs::space(store_.root(), error);
        if (!error && space.available < kMinFreeBytes)
            throw ApiError(409, "недостаточно места на диске для записи");
        Recording next;
        next.active = true;
        next.project = project;
        next.batch = store_.beginBatch(project);
        next.fps = std::clamp(body.value("fps", 2.0), 0.1, 30.0);
        next.maxFrames = action == "snapshot"
            ? 1 : std::clamp(body.value("max_frames", 300), 1, 20000);
        next.next = std::chrono::steady_clock::now();
        record_ = next;
        recording_ = true;
    }
    else if (action == "stop")
    {
        std::lock_guard<std::mutex> lock(recordMutex_);
        recording_ = false;
        if (recordQueue_.empty())
            record_.active = false;
    }
    else
        throw ApiError(400, "неизвестное действие записи");
    std::lock_guard<std::mutex> lock(recordMutex_);
    return recordingJson();
}

// ---------------------------------------------------------------- обучение

json TrainingService::trainingConfig() const
{
    return DatasetStore::readJson(configPath_).value("training", json::object());
}

void TrainingService::updateJob(const ActiveJob& job,
                                const std::function<void(json&)>& change)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const fs::path path = store_.root() / job.project / "jobs" / job.id / "job.json";
    json info = DatasetStore::readJson(path);
    if (info.empty())
        return;                          // запуск удалён
    change(info);
    DatasetStore::writeJson(path, info);
}

void TrainingService::finishJob(const ActiveJob& job, const std::string& state,
                                const std::string& message)
{
    updateJob(job, [&](json& info) {
        info["state"] = state;
        info["message"] = message;
        info["finished"] = unixTime();
    });
}

void TrainingService::launch(const std::shared_ptr<ActiveJob>& job, bool resume)
{
    // вызывается под mutex_; предыдущий поток уже сбросил active_ и завершается
    if (jobThread_.joinable())
        jobThread_.join();
    active_ = job;
    jobThread_ = std::thread([this, job, resume] {
        try
        {
            json info;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                info = DatasetStore::readJson(
                    store_.root() / job->project / "jobs" / job->id / "job.json");
            }
            if (info.value("target", "local") == "remote")
                runRemote(job, resume);
            else
                runLocal(job);
        }
        catch (const std::exception& error)
        {
            try
            {
                finishJob(*job, "failed", error.what());
            }
            catch (const std::exception&)
            {
            }
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (active_ == job)
            active_.reset();
    });
}

void TrainingService::recoverJobs()
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& project : store_.listProjects())
    {
        const std::string projectId = project.value("id", "");
        std::error_code error;
        for (fs::directory_iterator it(store_.root() / projectId / "jobs", error), end;
             !error && it != end; it.increment(error))
        {
            const fs::path path = it->path() / "job.json";
            json info = DatasetStore::readJson(path);
            if (info.empty() || terminalState(info.value("state", "failed")))
                continue;
            // Удалённое обучение переживает перезапуск платы; локальное — нет
            if (!active_ && info.value("target", "") == "remote" &&
                !info.value("remote_id", "").empty())
            {
                auto job = std::make_shared<ActiveJob>();
                job->project = projectId;
                job->id = info.value("id", "");
                launch(job, true);
                continue;
            }
            info["state"] = "failed";
            info["message"] = "обучение прервано перезапуском приложения";
            info["finished"] = unixTime();
            DatasetStore::writeJson(path, info);
        }
    }
}

json TrainingService::startJob(const std::string& project, const json& body,
                               const std::string& token)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (active_)
        throw ApiError(409, "уже выполняется обучение: " + active_->project + "/" +
                                active_->id);
    const int version = body.value("version", 0);
    const fs::path versionDirectory = store_.versionDir(project, version);
    const json versionInfo = DatasetStore::readJson(versionDirectory / "version.json");
    const json defaults = trainingConfig();

    const std::string target = body.value("target", "local");
    if (target != "local" && target != "remote")
        throw ApiError(400, "target: local или remote");
    const std::string task = versionInfo.value("task", "detect");
    if (target == "local" && board_ == "mtv3")
        throw ApiError(400, "на модуле MTV3 нет python: обучайте на внешнем сервере");

    const bool classify = task == "classify";
    const std::string fallbackModel =
        classify ? (board_ == "mtv3" ? "simple_cnn" : "mobilenet_v3_small")
                 : defaults.value("base_model", "yolo11n.pt");
    std::string baseModel = body.value("base_model", fallbackModel);
    if (baseModel.empty())
        baseModel = fallbackModel;
    const ModelEntry* entry = findModel(baseModel);
    if (classify)
    {
        if (!entry || !entry->classify)
            throw ApiError(400, "для классификации выберите модель-классификатор, "
                                "например mobilenet_v3_small или simple_cnn");
    }
    else
    {
        // вне каталога допускаются свои веса Ultralytics (*.pt) того же формата
        const bool modelNameValid = baseModel.size() > 3 && baseModel.size() <= 64 &&
            baseModel.compare(baseModel.size() - 3, 3, ".pt") == 0 &&
            std::all_of(baseModel.begin(), baseModel.end(), [](unsigned char symbol) {
                return std::isalnum(symbol) || symbol == '-' || symbol == '_' || symbol == '.';
            });
        if (!modelNameValid)
            throw ApiError(400, "базовая модель: имя файла .pt, например yolo11n.pt");
        if (entry && task == "segment" && !entry->segment)
            throw ApiError(400, std::string("у семейства ") + entry->family +
                                    " нет варианта сегментации: выберите YOLO11 или YOLOv8");
    }
    if (board_ == "mtv3" && entry && !entry->npu)
        throw ApiError(400, std::string("модель ") + entry->id + " содержит операции, которые "
                                "RKNN Toolkit 1.x для NPU RV1126 не конвертирует: "
                                "выберите другую модель");

    std::string serverUrl;
    if (target == "remote")
    {
        serverUrl = trimSlash(body.value("server_url", ""));
        if (serverUrl.compare(0, 7, "http://") != 0)
            throw ApiError(400, "адрес сервера должен иметь вид http://host:port");
        store_.updateProject(project, {{"server_url", serverUrl}});
    }

    const std::string id = store_.nextJobId(project);
    const fs::path directory = store_.projectDir(project) / "jobs" / id;
    fs::create_directories(directory);
    std::string names;
    for (const auto& name : versionInfo.value("classes", json::array()))
        names += name.get<std::string>() + "\n";
    writeText(directory / "classes.txt", names);
    if (target == "remote" && !token.empty())
    {
        writeText(directory / "token", token);
        chmod((directory / "token").c_str(), 0600);
    }
    const json info = {
        {"id", id},
        {"project", project},
        {"version", version},
        {"target", target},
        {"task", task},
        {"state", "queued"},
        {"message", ""},
        {"epochs", std::clamp(body.value("epochs", defaults.value("epochs", 50)), 1, 1000)},
        {"batch", std::clamp(body.value("batch", 8), 1, 128)},
        {"base_model", baseModel},
        {"image_size", versionInfo.value("image_size", 640)},
        {"classes", versionInfo.value("classes", json::array())},
        // классификация: как вырезались примеры (нужно при развёртывании)
        {"crop_padding", versionInfo.value("crop_padding", 0.0)},
        {"region", versionInfo.value("region", json::object())},
        {"server_url", serverUrl},
        {"remote_id", ""},
        {"created", unixTime()}};
    DatasetStore::writeJson(directory / "job.json", info);

    auto job = std::make_shared<ActiveJob>();
    job->project = project;
    job->id = id;
    launch(job, false);
    return info;
}

void TrainingService::runLocal(const std::shared_ptr<ActiveJob>& job)
{
    const fs::path directory = store_.root() / job->project / "jobs" / job->id;
    json info;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        info = DatasetStore::readJson(directory / "job.json");
    }
    const json settings = trainingConfig();
    fs::path script = settings.value("trainer_script", "train_dataset.py");
    if (script.is_relative())
        script = configDirectory_ / script;
    if (!fs::exists(script))
    {
        finishJob(*job, "failed", "не найден скрипт обучения: " + script.string());
        return;
    }
    const fs::path versionDirectory =
        store_.root() / job->project / "versions" / std::to_string(info.value("version", 0));
    const std::vector<std::string> arguments = {
        settings.value("python", "python3"), script.string(),
        "--data", versionDirectory.string(),
        "--out", directory.string(),
        "--epochs", std::to_string(info.value("epochs", 50)),
        "--batch", std::to_string(info.value("batch", 8)),
        "--model", info.value("base_model", "yolo11n.pt")};
    std::vector<char*> argv;
    for (const auto& argument : arguments)
        argv.push_back(const_cast<char*>(argument.c_str()));
    argv.push_back(nullptr);

    const std::string workDirectory = store_.root().string();   // кэш весов *.pt
    const int logFd = open((directory / "train.log").c_str(),
                           O_WRONLY | O_CREAT | O_TRUNC, 0644);
    const int nullFd = open("/dev/null", O_RDONLY);
    if (logFd < 0 || nullFd < 0)
    {
        if (logFd >= 0)
            close(logFd);
        if (nullFd >= 0)
            close(nullFd);
        finishJob(*job, "failed", "не могу создать журнал обучения");
        return;
    }

    const pid_t child = fork();
    if (child == 0)
    {
        // только async-signal-safe вызовы до exec
        setpgid(0, 0);
        prctl(PR_SET_PDEATHSIG, SIGTERM);    // тренер не переживает приложение
        if (chdir(workDirectory.c_str()) != 0)
            _exit(126);
        dup2(nullFd, 0);
        dup2(logFd, 1);
        dup2(logFd, 2);
        for (int fd = 3; fd < 1024; ++fd)    // не наследуем камеру, UART и :8081
            close(fd);
        if (nice(10) == -1)
        {
        }
        execvp(argv[0], argv.data());
        _exit(127);
    }
    close(logFd);
    close(nullFd);
    if (child < 0)
    {
        finishJob(*job, "failed", std::string("fork: ") + std::strerror(errno));
        return;
    }
    setpgid(child, child);
    updateJob(*job, [](json& value) { value["state"] = "running"; });

    int exitStatus = 0;
    auto killedAt = std::chrono::steady_clock::time_point{};
    bool terminated = false;
    for (;;)
    {
        const pid_t done = waitpid(child, &exitStatus, WNOHANG);
        if (done == child || (done < 0 && errno != EINTR))
            break;
        if (job->cancel && !terminated)
        {
            kill(-child, SIGTERM);
            terminated = true;
            killedAt = std::chrono::steady_clock::now();
        }
        else if (terminated &&
                 std::chrono::steady_clock::now() - killedAt > std::chrono::seconds(5))
            kill(-child, SIGKILL);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }

    const json status = DatasetStore::readJson(directory / "status.json");
    if (job->cancel)
    {
        finishJob(*job, stopping_ ? "failed" : "canceled",
                  stopping_ ? "обучение прервано остановкой приложения" : "отменено");
        return;
    }
    const bool exitedCleanly = WIFEXITED(exitStatus) && WEXITSTATUS(exitStatus) == 0;
    if (exitedCleanly && fs::exists(directory / "model.onnx"))
    {
        updateJob(*job, [&](json& value) {
            value["metrics"] = status.value("metrics", json::object());
        });
        finishJob(*job, "done", "");
        return;
    }
    std::string message = status.value("message", "");
    if (message.empty() && WIFEXITED(exitStatus) && WEXITSTATUS(exitStatus) == 127)
        message = "не удалось запустить " + arguments[0] + " (установлен ли python?)";
    if (message.empty())
        message = "скрипт обучения завершился с ошибкой, см. журнал";
    finishJob(*job, "failed", message);
}

void TrainingService::runRemote(const std::shared_ptr<ActiveJob>& job, bool resume)
{
    const fs::path directory = store_.root() / job->project / "jobs" / job->id;
    json info;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        info = DatasetStore::readJson(directory / "job.json");
    }
    const std::string server = info.value("server_url", "");
    std::vector<std::pair<std::string, std::string>> headers;
    {
        std::ifstream tokenFile(directory / "token");
        std::string token;
        if (std::getline(tokenFile, token) && !token.empty())
            headers.emplace_back("X-Train-Token", token);
    }

    std::string remoteId = info.value("remote_id", "");
    if (!resume || remoteId.empty())
    {
        updateJob(*job, [](json& value) { value["state"] = "uploading"; });
        const fs::path versionDirectory = store_.root() / job->project / "versions" /
                                          std::to_string(info.value("version", 0));
        const DatasetStore::TarPlan plan = DatasetStore::planTar(versionDirectory);
        HttpCall upload;
        upload.method = "POST";
        upload.url = server + "/jobs?epochs=" + std::to_string(info.value("epochs", 50)) +
                     "&batch=" + std::to_string(info.value("batch", 8)) +
                     "&model=" + info.value("base_model", "yolo11n.pt") +
                     "&rknn=" + (board_ == "mtv3" ? "1" : "0");
        upload.headers = headers;
        upload.headers.emplace_back("Content-Type", "application/x-tar");
        upload.streamLength = plan.total;
        upload.streamBody = [&plan](const HttpCall::ByteSink& sink) {
            return DatasetStore::writeTar(plan, sink);
        };
        upload.timeoutSeconds = 60;
        const HttpResult created = httpRequest(upload);
        const json answer = json::parse(created.body, nullptr, false);
        if (!created.ok() || !answer.is_object() || !answer.contains("id"))
        {
            finishJob(*job, "failed", "сервер обучения: " + remoteError(created));
            return;
        }
        remoteId = answer["id"].get<std::string>();
        updateJob(*job, [&](json& value) {
            value["remote_id"] = remoteId;
            value["state"] = "running";
        });
    }

    const std::string jobUrl = server + "/jobs/" + remoteId;
    int failures = 0;
    json status;
    for (;;)
    {
        for (int tick = 0; tick < 20 && !job->cancel; ++tick)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (job->cancel)
        {
            if (stopping_)
                return;                  // после перезапуска опрос продолжится
            HttpCall cancel;
            cancel.method = "POST";
            cancel.url = jobUrl + "/cancel";
            cancel.headers = headers;
            httpRequest(cancel);
            finishJob(*job, "canceled", "отменено");
            return;
        }
        HttpCall poll;
        poll.url = jobUrl;
        poll.headers = headers;
        const HttpResult polled = httpRequest(poll);
        status = json::parse(polled.body, nullptr, false);
        if (!polled.ok() || !status.is_object())
        {
            // сервер мог перезагружаться: ждём до ~10 минут
            if (polled.status == 404 || ++failures > 300)
            {
                finishJob(*job, "failed", "сервер обучения: " + remoteError(polled));
                return;
            }
            continue;
        }
        failures = 0;
        writeText(directory / "train.log", status.value("log_tail", ""));
        status.erase("log_tail");
        DatasetStore::writeJson(directory / "status.json", status);
        const std::string state = status.value("state", "");
        if (state == "failed" || state == "canceled")
        {
            finishJob(*job, "failed", status.value("message", "ошибка на сервере обучения"));
            return;
        }
        if (state == "done")
            break;
    }

    for (const char* file : {"model.onnx", "model.rknn"})
    {
        const bool isRknn = std::strcmp(file, "model.rknn") == 0;
        if (isRknn && !status.value("rknn", false))
            continue;
        HttpCall download;
        download.url = jobUrl + "/" + file;
        download.headers = headers;
        download.saveTo = (directory / (std::string(file) + ".part")).string();
        download.timeoutSeconds = 60;
        const HttpResult fetched = httpRequest(download);
        if (!fetched.ok())
        {
            finishJob(*job, "failed", std::string("не удалось скачать ") + file + ": " +
                                          remoteError(fetched));
            return;
        }
        fs::rename(download.saveTo, directory / file);
    }
    updateJob(*job, [&](json& value) {
        value["metrics"] = status.value("metrics", json::object());
    });
    finishJob(*job, "done", "");
}

json TrainingService::jobDetails(const std::string& project, const std::string& job)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const fs::path directory = store_.jobDir(project, job);
    json details = DatasetStore::readJson(directory / "job.json");
    details["status"] = DatasetStore::readJson(directory / "status.json");
    details["log"] = fileTail(directory / "train.log", 6000);
    details["has_onnx"] = fs::exists(directory / "model.onnx");
    details["has_rknn"] = fs::exists(directory / "model.rknn");
    return details;
}

void TrainingService::cancelJob(const std::string& project, const std::string& job)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const fs::path directory = store_.jobDir(project, job);
    if (active_ && active_->project == project && active_->id == job)
    {
        active_->cancel = true;
        return;
    }
    json info = DatasetStore::readJson(directory / "job.json");
    if (!terminalState(info.value("state", "")))
    {
        info["state"] = "canceled";
        info["message"] = "отменено";
        info["finished"] = unixTime();
        DatasetStore::writeJson(directory / "job.json", info);
    }
}

void TrainingService::deleteJob(const std::string& project, const std::string& job)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const fs::path directory = store_.jobDir(project, job);
    if (active_ && active_->project == project && active_->id == job)
        throw ApiError(409, "сначала остановите обучение");
    fs::remove_all(directory);
}

json TrainingService::deployJob(const std::string& project, const std::string& job)
{
    fs::path directory;
    json info;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        directory = store_.jobDir(project, job);
        info = DatasetStore::readJson(directory / "job.json");
    }
    if (info.value("state", "") != "done")
        throw ApiError(409, "обучение не завершено");
    const bool hasOnnx = fs::exists(directory / "model.onnx");
    const bool hasRknn = fs::exists(directory / "model.rknn");
    const std::string task = info.value("task", "detect");
    const bool segmentation = task == "segment";
    if (board_ == "mtv3" && !hasRknn)
        throw ApiError(409, "для MTV3 нужна модель RKNN: запустите сервер обучения "
                            "с параметром --rknn-python");
    if (board_ != "mtv3" && !hasOnnx)
        throw ApiError(409, "в запуске нет файла model.onnx");

    const int classCount = static_cast<int>(info.value("classes", json::array()).size());
    const int imageSize = info.value("image_size", 640);
    if (hasOnnx)
    {
        const std::string problem =
            validateOnnx(directory / "model.onnx", imageSize, classCount, task);
        if (!problem.empty())
            throw ApiError(409, "модель не развёрнута: " + problem);
    }

    // Модель копируется рядом с config.json: удаление проекта её не сломает
    const std::string base = project + "-" + job;
    const auto install = [&](const char* source, const std::string& target) {
        const fs::path destination = configDirectory_ / target;
        fs::path temporary = destination;
        temporary += ".part";
        fs::copy_file(directory / source, temporary, fs::copy_options::overwrite_existing);
        fs::rename(temporary, destination);
    };
    install("classes.txt", base + ".names");
    if (hasOnnx)
        install("model.onnx", base + ".onnx");
    if (hasRknn)
        install("model.rknn", base + ".rknn");

    json applied = {{"mode", "object_detection"}};
    const std::string error = editConfig_([&](json& config) {
        if (task == "classify")
        {
            // контракт train_dataset.py: RGB, x/255, область растянута до входа сети
            json& classifier = config["classification"];
            if (hasOnnx)
                classifier["model_onnx"] = base + ".onnx";
            if (hasRknn)
                classifier["model_rknn"] = base + ".rknn";
            classifier["class_names"] = info.value("classes", json::array());
            classifier["class_names_file"] = "";
            classifier["input_size"] = imageSize;
            classifier["resize_size"] = imageSize;
            classifier["center_crop"] = false;
            classifier["swap_rb"] = true;
            classifier["mean"] = {0.0, 0.0, 0.0};
            classifier["std"] = {1.0, 1.0, 1.0};
            const double padding = std::clamp(info.value("crop_padding", 0.0), 0.0, 1.0);
            classifier["crop_padding"] = padding;
            // Что классифицировать на видео: весь кадр, если так размечен датасет;
            // рамки blob-детектора, если они уже настроены; средняя рамка разметки
            // как ROI, если объекты размечены в одном месте кадра. Иначе область
            // остаётся прежней, а интерфейс просит задать её вручную.
            const json region = info.value("region", json::object());
            const json mean = region.value("roi", json::array());
            if (region.value("whole", true) || mean.size() != 4)
                classifier["region_mode"] = "whole";
            else if (classifier.value("region_mode", "whole") == "blob")
                ;                        // рамки даёт blob-детектор
            else if (!region.value("fixed", false))
                applied["region_unknown"] = true;
            else
            {
                const double w = mean[2].get<double>(), h = mean[3].get<double>();
                const double left = std::clamp(mean[0].get<double>() - w * padding, 0.0, 0.98);
                const double top = std::clamp(mean[1].get<double>() - h * padding, 0.0, 0.98);
                const double grid = 10000.0;
                classifier["region_mode"] = "roi";
                classifier["roi"] = {
                    std::round(left * grid) / grid, std::round(top * grid) / grid,
                    std::round(std::clamp(w * (1 + 2 * padding), 0.02, 1.0 - left) * grid) / grid,
                    std::round(std::clamp(h * (1 + 2 * padding), 0.02, 1.0 - top) * grid) / grid};
                applied["roi"] = classifier["roi"];
            }
            applied["mode"] = "classification";
            applied["region_mode"] = classifier.value("region_mode", "whole");
            config["general_params"]["processing_mode"] = "classification";
            return;
        }
        json& detector = config["object_detection"];
        if (hasOnnx)
            detector["model_onnx"] = base + ".onnx";
        if (hasRknn)
            detector["model_rknn"] = base + ".rknn";
        detector["class_names_file"] = base + ".names";
        detector["class_names"] = json::array();
        detector["input_width"] = imageSize;
        detector["input_height"] = imageSize;
        detector["output_layout"] = "channels_first";
        // YOLO-seg добавляет 32 коэффициента маски к каждому предсказанию
        detector["output_attributes"] = 4 + classCount + (segmentation ? 32 : 0);
        detector["output_has_objectness"] = false;
        detector["mask_coefficients"] = segmentation ? 32 : 0;   // нужен RKNN-декодеру
        config["general_params"]["processing_mode"] = "object_detection";
    });
    if (!error.empty())
        throw ApiError(500, "модель не применилась: " + error);
    applied["status"] = "ok";
    applied["model"] = base + (hasOnnx ? ".onnx" : ".rknn");
    return applied;
}

// ---------------------------------------------------------------- HTTP API

json TrainingService::info() const
{
    const json config = DatasetStore::readJson(configPath_);
    const json training = config.value("training", json::object());
    // Режим и активная модель — по конфигурации, с которой работает конвейер:
    // после «Применить» без «Сохранить» config.json на диске ещё хранит
    // прежнюю модель, и страница считала бы её работающей.
    json live = liveConfig_ ? liveConfig_() : json();
    if (!live.is_object())
        live = config;
    const std::string mode = live.value("general_params", json::object())
                                 .value("processing_mode", "");
    // активная модель — та, что работает в текущем режиме
    const json detector = live.value(
        mode == "classification" ? "classification" : "object_detection", json::object());
    std::error_code error;
    const auto space = fs::space(store_.root(), error);
    return {
        {"board", board_},
        {"models", modelCatalog()},
        {"local_training", board_ != "mtv3"},
        {"datasets_root", store_.root().string()},
        {"free_mb", error ? 0 : static_cast<long long>(space.available / (1024 * 1024))},
        {"language", config.value("general_params", json::object())
                         .value("ui_language", "ru")},
        {"processing_mode", mode},
        {"active_model", fs::path(detector.value(
             board_ == "mtv3" ? "model_rknn" : "model_onnx", "")).filename().string()},
        {"defaults", {
            {"epochs", training.value("epochs", 50)},
            {"image_size", training.value("image_size", 640)},
            {"base_model", training.value("base_model", "yolo11n.pt")},
            {"classifier", board_ == "mtv3" ? "simple_cnn" : "mobilenet_v3_small"},
            {"server_url", training.value("server_url", "")}}}};
}

json TrainingService::status()
{
    json result;
    {
        std::lock_guard<std::mutex> lock(recordMutex_);
        result["recording"] = recordingJson();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    result["job"] = active_ ? json{{"project", active_->project}, {"id", active_->id}}
                            : json(nullptr);
    return result;
}

bool TrainingService::matches(const std::string& request)
{
    for (const char* prefix : {"GET /train", "POST /train"})
    {
        const size_t length = std::strlen(prefix);
        if (request.compare(0, length, prefix) == 0 && request.size() > length &&
            (request[length] == ' ' || request[length] == '/' || request[length] == '?'))
            return true;
    }
    return false;
}

void TrainingService::handle(const std::string& raw, size_t bodyStart, int client)
{
    try
    {
        Request request;
        const size_t methodEnd = raw.find(' ');
        const size_t targetEnd = raw.find(' ', methodEnd + 1);
        if (methodEnd == std::string::npos || targetEnd == std::string::npos)
            throw ApiError(400, "некорректный запрос");
        request.method = raw.substr(0, methodEnd);
        std::string target = raw.substr(methodEnd + 1, targetEnd - methodEnd - 1);
        const size_t queryStart = target.find('?');
        if (queryStart != std::string::npos)
        {
            for (const auto& pair : split(target.substr(queryStart + 1), '&'))
            {
                const size_t equals = pair.find('=');
                if (equals != std::string::npos)
                    request.query[urlDecode(pair.substr(0, equals))] =
                        urlDecode(pair.substr(equals + 1));
            }
            target.resize(queryStart);
        }
        request.path = target;
        const size_t headersEnd = bodyStart == std::string::npos ? raw.size() : bodyStart;
        if (bodyStart != std::string::npos)
            request.body = raw.substr(bodyStart);
        std::string headers = raw.substr(0, headersEnd);
        for (char& symbol : headers)
            symbol = static_cast<char>(std::tolower(static_cast<unsigned char>(symbol)));
        const size_t tokenAt = headers.find("\r\nx-train-token:");
        if (tokenAt != std::string::npos)
        {
            const size_t valueStart = tokenAt + 16;
            const size_t valueEnd = raw.find("\r\n", valueStart);
            std::string token = raw.substr(valueStart, valueEnd - valueStart);
            const size_t first = token.find_first_not_of(' ');
            request.token = first == std::string::npos ? "" : token.substr(first);
        }

        if (request.path == "/train" || request.path == "/train/")
        {
            reply(client, 200, "text/html; charset=utf-8", kTrainingPage);
            return;
        }
        if (request.path.compare(0, sizeof(kApiPrefix) - 1, kApiPrefix) != 0)
            throw ApiError(404, "нет такой страницы");
        std::vector<std::string> segments;
        for (const auto& segment : split(request.path.substr(sizeof(kApiPrefix) - 1), '/'))
            segments.push_back(urlDecode(segment));
        route(request, segments, client);
    }
    catch (const ApiError& error)
    {
        replyJson(client, {{"error", error.what()}}, error.status);
    }
    catch (const json::exception& error)
    {
        replyJson(client, {{"error", std::string("некорректный json: ") + error.what()}}, 400);
    }
    catch (const std::exception& error)
    {
        replyJson(client, {{"error", error.what()}}, 500);
    }
}

void TrainingService::route(const Request& request,
                            const std::vector<std::string>& segments, int client)
{
    const bool isPost = request.method == "POST";
    const std::string first = segments.empty() ? "info" : segments[0];
    if (first == "info")
    {
        replyJson(client, info());
    }
    else if (first == "status")
    {
        replyJson(client, status());
    }
    else if (first == "server-check")
    {
        const auto url = request.query.find("url");
        if (url == request.query.end())
            throw ApiError(400, "не указан адрес сервера");
        HttpCall check;
        check.url = trimSlash(url->second) + "/health";
        check.timeoutSeconds = 5;
        if (!request.token.empty())
            check.headers.emplace_back("X-Train-Token", request.token);
        const HttpResult result = httpRequest(check);
        const json answer = json::parse(result.body, nullptr, false);
        if (!result.ok() || !answer.is_object())
            replyJson(client, {{"ok", false}, {"error", remoteError(result)}});
        else
            replyJson(client, {{"ok", true}, {"server", answer}});
    }
    else if (first == "projects" && segments.size() == 1)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (isPost)
            replyJson(client, store_.createProject(json::parse(request.body)));
        else
            replyJson(client, store_.listProjects());
    }
    else if (first == "projects")
    {
        const json body = isPost && !request.body.empty() ? json::parse(request.body)
                                                         : json::object();
        routeProject(request, segments, body, client);
    }
    else
        throw ApiError(404, "нет такого метода API");
}

void TrainingService::routeProject(const Request& request,
                                   const std::vector<std::string>& segments,
                                   const json& body, int client)
{
    const bool isPost = request.method == "POST";
    const std::string& project = segments[1];
    const std::string section = segments.size() > 2 ? segments[2] : "";
    const std::string item = segments.size() > 3 ? segments[3] : "";
    const std::string action = segments.size() > 4 ? segments[4] : "";

    if (section == "images" && !isPost && !item.empty())
    {
        // кадры неизменяемы — браузер может кэшировать
        sendFile(client, store_.imagePath(project, item), "image/jpeg",
                 "Cache-Control: max-age=86400\r\n");
        return;
    }
    if (section == "versions" && action == "dataset.tar")
    {
        const DatasetStore::TarPlan plan =
            DatasetStore::planTar(store_.versionDir(project, std::atoi(item.c_str())));
        const std::string head = responseHead(
            200, "application/x-tar", plan.total,
            "Content-Disposition: attachment; filename=\"" + project + "-v" +
                std::to_string(std::atoi(item.c_str())) + ".tar\"\r\n");
        if (sendAll(client, head.data(), head.size()))
            DatasetStore::writeTar(plan, [client](const char* data, size_t size) {
                return sendAll(client, data, size);
            });
        return;
    }
    if (section == "jobs" && !item.empty())
    {
        routeJob(request, project, segments, client);
        return;
    }
    if (section == "jobs" && isPost)
    {
        replyJson(client, startJob(project, body, request.token));
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    const bool busy = active_ && active_->project == project;
    if (section.empty())
    {
        replyJson(client, isPost ? store_.updateProject(project, body)
                                 : store_.project(project));
    }
    else if (section == "delete" && isPost)
    {
        bool recordingHere;
        {
            std::lock_guard<std::mutex> recordLock(recordMutex_);
            recordingHere = record_.active && record_.project == project;
        }
        if (busy || recordingHere)
            throw ApiError(409, "в проекте идёт запись или обучение");
        store_.deleteProject(project);
        replyJson(client, {{"status", "ok"}});
    }
    else if (section == "classes" && item == "delete" && isPost)
    {
        store_.deleteClass(project, body.at("index").get<int>());
        replyJson(client, store_.project(project));
    }
    else if (section == "record" && isPost)
    {
        replyJson(client, record(project, body));
    }
    else if (section == "images" && item == "delete" && isPost)
    {
        store_.deleteImages(project, body.at("names"));
        replyJson(client, {{"status", "ok"}});
    }
    else if (section == "images")
    {
        replyJson(client, store_.listImages(project));
    }
    else if (section == "labels" && isPost && !item.empty())
    {
        store_.saveLabels(project, item, body);
        replyJson(client, {{"status", "ok"}});
    }
    else if (section == "versions" && isPost && item.empty())
    {
        replyJson(client, store_.createVersion(project, body));
    }
    else if (section == "versions" && isPost && action == "delete")
    {
        if (busy)
            throw ApiError(409, "версия может использоваться идущим обучением");
        store_.deleteVersion(project, std::atoi(item.c_str()));
        replyJson(client, {{"status", "ok"}});
    }
    else
        throw ApiError(404, "нет такого метода API");
}

void TrainingService::routeJob(const Request& request, const std::string& project,
                               const std::vector<std::string>& segments, int client)
{
    const bool isPost = request.method == "POST";
    const std::string& job = segments[3];
    const std::string action = segments.size() > 4 ? segments[4] : "";
    if (action.empty() && !isPost)
    {
        replyJson(client, jobDetails(project, job));
    }
    else if (action == "cancel" && isPost)
    {
        cancelJob(project, job);
        replyJson(client, {{"status", "ok"}});
    }
    else if (action == "delete" && isPost)
    {
        deleteJob(project, job);
        replyJson(client, {{"status", "ok"}});
    }
    else if (action == "deploy" && isPost)
    {
        replyJson(client, deployJob(project, job));
    }
    else if (action == "model.onnx" || action == "model.rknn" || action == "train.log")
    {
        fs::path directory;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            directory = store_.jobDir(project, job);
        }
        const bool isLog = action == "train.log";
        sendFile(client, directory / action,
                 isLog ? "text/plain; charset=utf-8" : "application/octet-stream",
                 isLog ? "Cache-Control: no-store\r\n"
                       : "Content-Disposition: attachment; filename=\"" + project + "-" +
                             job + action.substr(action.find('.')) + "\"\r\n");
    }
    else
        throw ApiError(404, "нет такого метода API");
}
