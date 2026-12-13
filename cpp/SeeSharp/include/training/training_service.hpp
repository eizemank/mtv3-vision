#pragma once
// TrainingService — режим обучения нейросети в веб-интерфейсе (/train):
//   запись кадров входного видеопотока -> разметка -> версия датасета ->
//   обучение (на плате или на внешнем сервере) -> развёртывание модели.
//
// Обслуживает страницу /train и API /train/api/*; кадры получает из sink
// конвейера (onFrame). Обучение на плате — дочерний процесс python
// (common/nn/train_dataset.py), на сервере — common/nn/train_server.py.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>

#include "training/dataset_store.hpp"

class TrainingService
{
public:
    /// Изменить действующую конфигурацию, применить к живому конвейеру и
    /// сохранить в config.json; "" = успех
    using ConfigEditor =
        std::function<std::string(const std::function<void(nlohmann::json&)>&)>;

    /// Конфигурация, с которой сейчас работает конвейер. После «Применить» она
    /// отличается от config.json на диске, пока её не сохранят.
    using ConfigSource = std::function<nlohmann::json()>;

    /// board: "mtv3" | "cm5" | "host". Без liveConfig активная модель
    /// определяется по config.json на диске.
    TrainingService(const nlohmann::json& config, std::string configPath,
                    std::string board, ConfigEditor editConfig,
                    ConfigSource liveConfig = {});
    ~TrainingService();

    TrainingService(const TrainingService&) = delete;
    TrainingService& operator=(const TrainingService&) = delete;

    /// Вызывается из sink конвейера на каждый кадр; вне записи почти бесплатно
    void onFrame(const cv::Mat& frame);

    /// true — запрос адресован режиму обучения (GET|POST /train...)
    static bool matches(const std::string& request);
    void handle(const std::string& request, size_t bodyStart, int client);

private:
    struct Request
    {
        std::string method;
        std::string path;
        std::string body;
        std::map<std::string, std::string> query;
        std::string token;               // заголовок X-Train-Token
    };
    struct ActiveJob
    {
        std::string project;
        std::string id;
        std::atomic<bool> cancel{false};
    };
    struct Recording
    {
        bool active = false;
        std::string project;
        std::string batch;
        std::string message;
        double fps = 2.0;
        int maxFrames = 0;
        int queued = 0;                  // кадров принято в очередь записи
        int saved = 0;                   // кадров записано на диск
        std::chrono::steady_clock::time_point next{};
    };

    void route(const Request& request, const std::vector<std::string>& segments, int client);
    void routeProject(const Request& request, const std::vector<std::string>& segments,
                      const nlohmann::json& body, int client);
    void routeJob(const Request& request, const std::string& project,
                  const std::vector<std::string>& segments, int client);

    nlohmann::json info() const;
    nlohmann::json status();
    nlohmann::json record(const std::string& project, const nlohmann::json& body);
    nlohmann::json recordingJson() const;        // под recordMutex_
    void writerLoop();

    nlohmann::json startJob(const std::string& project, const nlohmann::json& body,
                            const std::string& token);
    nlohmann::json jobDetails(const std::string& project, const std::string& job);
    void cancelJob(const std::string& project, const std::string& job);
    void deleteJob(const std::string& project, const std::string& job);
    nlohmann::json deployJob(const std::string& project, const std::string& job);
    void launch(const std::shared_ptr<ActiveJob>& job, bool resume);
    void runLocal(const std::shared_ptr<ActiveJob>& job);
    void runRemote(const std::shared_ptr<ActiveJob>& job, bool resume);
    void updateJob(const ActiveJob& job, const std::function<void(nlohmann::json&)>& change);
    void finishJob(const ActiveJob& job, const std::string& state, const std::string& message);
    void recoverJobs();
    nlohmann::json trainingConfig() const;

    DatasetStore store_;
    std::string configPath_;
    std::filesystem::path configDirectory_;
    std::string board_;
    ConfigEditor editConfig_;
    ConfigSource liveConfig_;

    std::mutex mutex_;                   // хранилище и состояние запусков
    std::shared_ptr<ActiveJob> active_;
    std::thread jobThread_;
    std::atomic<bool> stopping_{false};  // деструктор: не отменять задачу на сервере

    std::atomic<bool> recording_{false};
    mutable std::mutex recordMutex_;
    std::condition_variable recordReady_;
    std::deque<std::pair<std::filesystem::path, cv::Mat>> recordQueue_;
    Recording record_;
    bool writerRunning_ = true;
    std::thread writerThread_;
};
