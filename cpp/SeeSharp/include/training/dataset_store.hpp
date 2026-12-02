#pragma once
// DatasetStore — файловое хранилище проектов обучения (кадры, разметка YOLO,
// версии датасета). Раскладка на диске:
//
//   <root>/<project>/project.json
//   <root>/<project>/images/<batch>_<seq>.jpg     записанные кадры
//   <root>/<project>/labels/<batch>_<seq>.txt     YOLO: class cx cy w h (0..1)
//   <root>/<project>/versions/<n>/                неизменяемый снимок датасета
//       version.json, data.yaml, images/{train,val,test}, labels/{train,val,test}
//   <root>/<project>/jobs/<id>/                   запуски обучения
//
// Наличие файла разметки = кадр размечен; пустой файл = «объектов нет».
// SRP: только файловая система и json, без сети и потоков. Внешняя
// синхронизация — на вызывающей стороне (TrainingService).

#include <cstdint>
#include <filesystem>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

/// Ошибка API с HTTP-статусом; текст уходит пользователю в веб-интерфейс
struct ApiError : std::runtime_error
{
    int status;
    ApiError(int statusCode, const std::string& message)
        : std::runtime_error(message), status(statusCode) {}
};

class DatasetStore
{
public:
    struct TarEntry
    {
        std::string name;
        std::filesystem::path path;
        uint64_t size = 0;
    };
    struct TarPlan
    {
        std::vector<TarEntry> entries;
        uint64_t total = 0;              // точный размер архива в байтах
    };
    using ByteSink = std::function<bool(const char*, size_t)>;

    explicit DatasetStore(std::filesystem::path root);

    const std::filesystem::path& root() const { return root_; }

    static bool validId(const std::string& id);
    static bool validFileName(const std::string& name);
    static nlohmann::json readJson(const std::filesystem::path& path);
    static void writeJson(const std::filesystem::path& path, const nlohmann::json& value);

    std::filesystem::path projectDir(const std::string& project) const;
    std::filesystem::path imagePath(const std::string& project, const std::string& name) const;
    std::filesystem::path versionDir(const std::string& project, int version) const;
    std::filesystem::path jobDir(const std::string& project, const std::string& job) const;

    nlohmann::json listProjects() const;
    nlohmann::json project(const std::string& project) const;
    nlohmann::json createProject(const nlohmann::json& body);
    nlohmann::json updateProject(const std::string& project, const nlohmann::json& patch);
    void deleteProject(const std::string& project);
    void deleteClass(const std::string& project, int index);

    /// Новая серия записи; возвращает метку вида "b003"
    std::string beginBatch(const std::string& project);
    /// Следующий номер запуска обучения вида "j002"
    std::string nextJobId(const std::string& project);

    nlohmann::json listImages(const std::string& project) const;
    void deleteImages(const std::string& project, const nlohmann::json& names);
    void saveLabels(const std::string& project, const std::string& name,
                    const nlohmann::json& body);

    nlohmann::json createVersion(const std::string& project, const nlohmann::json& options);
    void deleteVersion(const std::string& project, int version);

    static TarPlan planTar(const std::filesystem::path& directory);
    static bool writeTar(const TarPlan& plan, const ByteSink& sink);

private:
    std::filesystem::path root_;
};
