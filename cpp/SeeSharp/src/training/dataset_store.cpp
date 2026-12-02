#include "training/dataset_store.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <random>
#include <sstream>

namespace fs = std::filesystem;
using nlohmann::json;

namespace
{
const char* const kPalette[] = {
    "#8b5cf6", "#f97316", "#10b981", "#ef4444", "#3b82f6", "#eab308",
    "#ec4899", "#14b8a6", "#84cc16", "#f43f5e", "#06b6d4", "#d946ef"};
constexpr size_t kPaletteSize = sizeof(kPalette) / sizeof(kPalette[0]);
constexpr size_t kMaxClasses = 80;

/// Имя от пользователя: без управляющих символов, обрезка по границе UTF-8
std::string cleanName(const std::string& raw, size_t maxBytes)
{
    std::string name;
    for (unsigned char symbol : raw)
        if (symbol >= 0x20 && symbol != 0x7f)
            name.push_back(static_cast<char>(symbol));
    const size_t first = name.find_first_not_of(' ');
    if (first == std::string::npos)
        return {};
    name = name.substr(first, name.find_last_not_of(' ') - first + 1);
    if (name.size() > maxBytes)
    {
        name.resize(maxBytes);
        while (!name.empty() && (static_cast<unsigned char>(name.back()) & 0xC0) == 0x80)
            name.pop_back();
        if (!name.empty() && static_cast<unsigned char>(name.back()) >= 0xC0)
            name.pop_back();
    }
    return name;
}

std::string slug(const std::string& name)
{
    std::string id;
    for (unsigned char symbol : name)
    {
        if (std::isalnum(symbol) && symbol < 0x80)
            id.push_back(static_cast<char>(std::tolower(symbol)));
        else if ((symbol == ' ' || symbol == '-' || symbol == '_') &&
                 !id.empty() && id.back() != '-')
            id.push_back('-');
    }
    while (!id.empty() && id.back() == '-')
        id.pop_back();
    if (id.size() > 32)
        id.resize(32);
    return id.empty() ? "project" : id;
}

size_t countFiles(const fs::path& directory)
{
    std::error_code error;
    size_t count = 0;
    for (fs::directory_iterator it(directory, error), end; !error && it != end;
         it.increment(error))
        if (it->is_regular_file(error))
            ++count;
    return count;
}

std::vector<std::string> sortedFiles(const fs::path& directory, const char* extension)
{
    std::vector<std::string> names;
    std::error_code error;
    for (fs::directory_iterator it(directory, error), end; !error && it != end;
         it.increment(error))
        if (it->is_regular_file(error) && it->path().extension() == extension)
            names.push_back(it->path().filename().string());
    std::sort(names.begin(), names.end());
    return names;
}

/// Строки разметки -> [[class, cx, cy, w, h], ...]. Мультилиния хранится той же
/// строкой с хвостом: "class cx cy w h L|P x1 y1 x2 y2 ..." (L — ломаная,
/// P — замкнутый контур) и читается как [class, cx, cy, w, h, "L", x1, y1, ...];
/// первые пять полей — рамка вокруг точек, она и идёт в обучение детектора.
json readBoxes(const fs::path& path)
{
    json boxes = json::array();
    std::ifstream input(path);
    std::string line;
    while (std::getline(input, line))
    {
        std::istringstream fields(line);
        int classId;
        double x, y, w, h;
        if (!(fields >> classId >> x >> y >> w >> h))
            continue;
        json box = {classId, x, y, w, h};
        std::string kind;
        if (fields >> kind && (kind == "L" || kind == "P"))
        {
            box.push_back(kind);
            double coordinate;
            while (fields >> coordinate)
                box.push_back(coordinate);
        }
        boxes.push_back(std::move(box));
    }
    return boxes;
}

enum class LabelFormat
{
    Project,    // рамка + точки мультилинии (разметка проекта)
    Detection,  // YOLO detect: только рамки
    Segments    // YOLO segment: "class x1 y1 x2 y2 ..." — контур объекта
};

void writeBoxes(const fs::path& path, const json& boxes,
                LabelFormat format = LabelFormat::Project)
{
    fs::path temporary = path;
    temporary += ".tmp";
    {
        std::ofstream output(temporary, std::ios::trunc);
        char text[96];
        const auto append = [&text](std::string& line, double value) {
            std::snprintf(text, sizeof(text), " %.6f", value);
            line += text;
        };
        for (const auto& box : boxes)
        {
            const double cx = box[1].get<double>(), cy = box[2].get<double>();
            const double w = box[3].get<double>(), h = box[4].get<double>();
            std::string line = std::to_string(box[0].get<int>());
            if (format == LabelFormat::Segments)
            {
                if (box.size() >= 6 + 3 * 2)
                {
                    // ломаная замыкается: маске нужен контур
                    for (size_t i = 6; i < box.size(); ++i)
                        append(line, box[i].get<double>());
                }
                else
                {
                    // рамка или отрезок из двух точек: прямоугольная маска
                    for (const auto& corner : {std::pair<double, double>{-1, -1},
                                               {1, -1}, {1, 1}, {-1, 1}})
                    {
                        append(line, cx + corner.first * w / 2);
                        append(line, cy + corner.second * h / 2);
                    }
                }
                output << line << '\n';
                continue;
            }
            for (double value : {cx, cy, w, h})
                append(line, value);
            if (format == LabelFormat::Project && box.size() > 6)
            {
                line += " " + box[5].get<std::string>();
                for (size_t i = 6; i < box.size(); ++i)
                    append(line, box[i].get<double>());
            }
            output << line << '\n';
        }
        if (!output)
            throw ApiError(500, "ошибка записи разметки " + path.string());
    }
    fs::rename(temporary, path);
}

json classList(const json& names, const json& previous)
{
    json classes = json::array();
    for (const auto& item : names)
    {
        const std::string name = cleanName(
            item.is_object() ? item.value("name", "") : item.get<std::string>(), 40);
        if (name.empty())
            continue;
        if (classes.size() >= kMaxClasses)
            throw ApiError(400, "слишком много классов (максимум 80)");
        const size_t index = classes.size();
        std::string color = kPalette[index % kPaletteSize];
        if (item.is_object() && item.contains("color") && item["color"].is_string())
        {
            const std::string requested = item["color"].get<std::string>();
            if (requested.size() == 7 && requested[0] == '#' &&
                requested.find_first_not_of("0123456789abcdefABCDEF", 1) == std::string::npos)
                color = requested;
        }
        else if (index < previous.size())
            color = previous[index].value("color", color);
        classes.push_back({{"name", name}, {"color", color}});
    }
    return classes;
}

void tarHeader(char* header, const std::string& name, uint64_t size, std::time_t modified)
{
    std::memset(header, 0, 512);
    std::snprintf(header, 100, "%s", name.c_str());
    std::snprintf(header + 100, 8, "%07o", 0644u);
    std::snprintf(header + 108, 8, "%07o", 0u);
    std::snprintf(header + 116, 8, "%07o", 0u);
    std::snprintf(header + 124, 12, "%011llo", static_cast<unsigned long long>(size));
    std::snprintf(header + 136, 12, "%011llo", static_cast<unsigned long long>(modified));
    std::memset(header + 148, ' ', 8);
    header[156] = '0';
    std::memcpy(header + 257, "ustar", 6);
    header[263] = '0';
    header[264] = '0';
    unsigned checksum = 0;
    for (int i = 0; i < 512; ++i)
        checksum += static_cast<unsigned char>(header[i]);
    std::snprintf(header + 148, 8, "%06o", checksum);
    header[155] = ' ';
}

/// Жёсткая ссылка не занимает места; на ФС без ссылок (FAT, DrvFS) — копия
void linkOrCopy(const fs::path& from, const fs::path& to)
{
    std::error_code error;
    fs::create_hard_link(from, to, error);
    if (error)
        fs::copy_file(from, to, fs::copy_options::overwrite_existing);
}
} // namespace

DatasetStore::DatasetStore(fs::path root) : root_(std::move(root))
{
    std::error_code error;
    fs::create_directories(root_, error);
}

bool DatasetStore::validId(const std::string& id)
{
    if (id.empty() || id.size() > 48)
        return false;
    return std::all_of(id.begin(), id.end(), [](unsigned char symbol) {
        return (symbol >= 'a' && symbol <= 'z') || (symbol >= '0' && symbol <= '9') ||
               symbol == '-' || symbol == '_';
    });
}

bool DatasetStore::validFileName(const std::string& name)
{
    if (name.empty() || name.size() > 80 || name[0] == '.' ||
        name.find("..") != std::string::npos)
        return false;
    return std::all_of(name.begin(), name.end(), [](unsigned char symbol) {
        return std::isalnum(symbol) || symbol == '-' || symbol == '_' || symbol == '.';
    });
}

json DatasetStore::readJson(const fs::path& path)
{
    std::ifstream input(path);
    if (!input)
        return json::object();
    try
    {
        json value;
        input >> value;
        return value.is_object() ? value : json::object();
    }
    catch (const json::exception&)
    {
        return json::object();
    }
}

void DatasetStore::writeJson(const fs::path& path, const json& value)
{
    fs::path temporary = path;
    temporary += ".tmp";
    {
        std::ofstream output(temporary, std::ios::trunc);
        output << value.dump(2) << '\n';
        if (!output)
            throw ApiError(500, "ошибка записи " + path.string());
    }
    fs::rename(temporary, path);
}

fs::path DatasetStore::projectDir(const std::string& project) const
{
    if (!validId(project))
        throw ApiError(400, "недопустимое имя проекта");
    const fs::path directory = root_ / project;
    if (!fs::exists(directory / "project.json"))
        throw ApiError(404, "проект не найден: " + project);
    return directory;
}

fs::path DatasetStore::imagePath(const std::string& project, const std::string& name) const
{
    if (!validFileName(name))
        throw ApiError(400, "недопустимое имя файла");
    return projectDir(project) / "images" / name;
}

fs::path DatasetStore::versionDir(const std::string& project, int version) const
{
    const fs::path directory = projectDir(project) / "versions" / std::to_string(version);
    if (version < 1 || !fs::exists(directory / "version.json"))
        throw ApiError(404, "версия датасета не найдена");
    return directory;
}

fs::path DatasetStore::jobDir(const std::string& project, const std::string& job) const
{
    if (!validId(job))
        throw ApiError(400, "недопустимый номер запуска");
    const fs::path directory = projectDir(project) / "jobs" / job;
    if (!fs::exists(directory / "job.json"))
        throw ApiError(404, "запуск обучения не найден");
    return directory;
}

json DatasetStore::listProjects() const
{
    json projects = json::array();
    std::vector<std::string> ids;
    std::error_code error;
    for (fs::directory_iterator it(root_, error), end; !error && it != end;
         it.increment(error))
        if (fs::exists(it->path() / "project.json"))
            ids.push_back(it->path().filename().string());
    std::sort(ids.begin(), ids.end());
    for (const auto& id : ids)
    {
        if (!validId(id))
            continue;
        const fs::path directory = root_ / id;
        json info = readJson(directory / "project.json");
        const auto images = sortedFiles(directory / "images", ".jpg");
        size_t versions = 0;
        std::error_code versionError;
        for (fs::directory_iterator it(directory / "versions", versionError), end;
             !versionError && it != end; it.increment(versionError))
            if (fs::exists(it->path() / "version.json"))
                ++versions;
        projects.push_back({
            {"id", id},
            {"name", info.value("name", id)},
            {"classes", info.value("classes", json::array())},
            {"images", images.size()},
            {"annotated", countFiles(directory / "labels")},
            {"versions", versions},
            {"cover", images.empty() ? "" : images.front()}});
    }
    return projects;
}

json DatasetStore::project(const std::string& project) const
{
    const fs::path directory = projectDir(project);
    json info = readJson(directory / "project.json");
    json result = {
        {"id", project},
        {"name", info.value("name", project)},
        {"classes", info.value("classes", json::array())},
        {"server_url", info.value("server_url", "")},
        {"images", countFiles(directory / "images")},
        {"annotated", countFiles(directory / "labels")},
        {"versions", json::array()},
        {"jobs", json::array()}};

    std::error_code error;
    std::vector<int> versions;
    for (fs::directory_iterator it(directory / "versions", error), end;
         !error && it != end; it.increment(error))
        if (fs::exists(it->path() / "version.json"))
            versions.push_back(std::atoi(it->path().filename().string().c_str()));
    std::sort(versions.begin(), versions.end());
    for (int version : versions)
        result["versions"].push_back(
            readJson(directory / "versions" / std::to_string(version) / "version.json"));

    std::vector<std::string> jobs;
    for (fs::directory_iterator it(directory / "jobs", error), end;
         !error && it != end; it.increment(error))
        if (fs::exists(it->path() / "job.json"))
            jobs.push_back(it->path().filename().string());
    std::sort(jobs.begin(), jobs.end());
    for (const auto& job : jobs)
        result["jobs"].push_back(readJson(directory / "jobs" / job / "job.json"));
    return result;
}

json DatasetStore::createProject(const json& body)
{
    const std::string name = cleanName(body.value("name", ""), 60);
    if (name.empty())
        throw ApiError(400, "укажите название проекта");
    const std::string base = slug(name);
    std::string id = base;
    for (int suffix = 2; fs::exists(root_ / id); ++suffix)
        id = base + "-" + std::to_string(suffix);

    const fs::path directory = root_ / id;
    fs::create_directories(directory / "images");
    fs::create_directories(directory / "labels");
    fs::create_directories(directory / "versions");
    fs::create_directories(directory / "jobs");
    writeJson(directory / "project.json", {
        {"id", id},
        {"name", name},
        {"created", static_cast<long long>(std::time(nullptr))},
        {"classes", classList(body.value("classes", json::array()), json::array())},
        {"next_batch", 1},
        {"next_version", 1},
        {"next_job", 1},
        {"server_url", ""}});
    return project(id);
}

json DatasetStore::updateProject(const std::string& project, const json& patch)
{
    const fs::path directory = projectDir(project);
    json info = readJson(directory / "project.json");
    if (patch.contains("name"))
    {
        const std::string name = cleanName(patch["name"].get<std::string>(), 60);
        if (name.empty())
            throw ApiError(400, "название проекта не может быть пустым");
        info["name"] = name;
    }
    if (patch.contains("classes"))
    {
        // Список только дополняется/переименовывается: индексы классов уже
        // записаны в файлах разметки. Удаление — отдельной операцией.
        const json previous = info.value("classes", json::array());
        json classes = classList(patch["classes"], previous);
        if (classes.size() < previous.size())
            throw ApiError(400, "удаляйте классы отдельной командой");
        info["classes"] = classes;
    }
    if (patch.contains("server_url"))
        info["server_url"] = cleanName(patch["server_url"].get<std::string>(), 200);
    writeJson(directory / "project.json", info);
    return this->project(project);
}

void DatasetStore::deleteProject(const std::string& project)
{
    fs::remove_all(projectDir(project));
}

void DatasetStore::deleteClass(const std::string& project, int index)
{
    const fs::path directory = projectDir(project);
    json info = readJson(directory / "project.json");
    json classes = info.value("classes", json::array());
    if (index < 0 || index >= static_cast<int>(classes.size()))
        throw ApiError(400, "нет такого класса");
    classes.erase(classes.begin() + index);
    info["classes"] = classes;

    // Рамки удалённого класса убираются, старшие индексы сдвигаются
    for (const auto& name : sortedFiles(directory / "labels", ".txt"))
    {
        const fs::path path = directory / "labels" / name;
        const json boxes = readBoxes(path);
        json kept = json::array();
        bool changed = false;
        for (auto box : boxes)
        {
            const int classId = box[0].get<int>();
            if (classId == index)
            {
                changed = true;
                continue;
            }
            if (classId > index)
            {
                box[0] = classId - 1;
                changed = true;
            }
            kept.push_back(box);
        }
        if (changed)
            writeBoxes(path, kept);
    }
    writeJson(directory / "project.json", info);
}

std::string DatasetStore::beginBatch(const std::string& project)
{
    const fs::path directory = projectDir(project);
    json info = readJson(directory / "project.json");
    const int batch = info.value("next_batch", 1);
    info["next_batch"] = batch + 1;
    writeJson(directory / "project.json", info);
    fs::create_directories(directory / "images");
    char tag[16];
    std::snprintf(tag, sizeof(tag), "b%03d", batch);
    return tag;
}

std::string DatasetStore::nextJobId(const std::string& project)
{
    const fs::path directory = projectDir(project);
    json info = readJson(directory / "project.json");
    const int job = info.value("next_job", 1);
    info["next_job"] = job + 1;
    writeJson(directory / "project.json", info);
    char tag[16];
    std::snprintf(tag, sizeof(tag), "j%03d", job);
    return tag;
}

json DatasetStore::listImages(const std::string& project) const
{
    const fs::path directory = projectDir(project);
    json images = json::array();
    for (const auto& name : sortedFiles(directory / "images", ".jpg"))
    {
        const fs::path labels =
            directory / "labels" / fs::path(name).replace_extension(".txt");
        const bool annotated = fs::exists(labels);
        images.push_back({
            {"name", name},
            {"batch", name.substr(0, name.find('_'))},
            {"annotated", annotated},
            {"boxes", annotated ? readBoxes(labels) : json::array()}});
    }
    return images;
}

void DatasetStore::deleteImages(const std::string& project, const json& names)
{
    const fs::path directory = projectDir(project);
    std::error_code error;
    for (const auto& item : names)
    {
        const std::string name = item.get<std::string>();
        if (!validFileName(name))
            throw ApiError(400, "недопустимое имя файла");
        fs::remove(directory / "images" / name, error);
        fs::remove(directory / "labels" / fs::path(name).replace_extension(".txt"), error);
    }
}

void DatasetStore::saveLabels(const std::string& project, const std::string& name,
                              const json& body)
{
    const fs::path image = imagePath(project, name);
    if (!fs::exists(image))
        throw ApiError(404, "кадр не найден");
    const fs::path directory = projectDir(project);
    const fs::path labels =
        directory / "labels" / fs::path(name).replace_extension(".txt");
    if (!body.value("annotated", true))
    {
        std::error_code error;
        fs::remove(labels, error);
        return;
    }

    const int classCount = static_cast<int>(
        readJson(directory / "project.json").value("classes", json::array()).size());
    json boxes = json::array();
    for (const auto& box : body.value("boxes", json::array()))
    {
        if (!box.is_array() || box.size() < 5)
            throw ApiError(400, "рамка должна быть [class, cx, cy, w, h]");
        const int classId = box[0].get<int>();
        if (classId < 0 || classId >= classCount)
            throw ApiError(400, "рамка ссылается на несуществующий класс");
        if (box.size() > 5)
        {
            // Мультилиния: рамка пересчитывается по точкам, клиенту не доверяем
            const std::string kind = box[5].get<std::string>();
            const size_t values = box.size() - 6;
            const size_t points = values / 2;
            if ((kind != "L" && kind != "P") || values % 2 != 0 ||
                points < (kind == "P" ? 3u : 2u) || points > 200)
                throw ApiError(400, "мультилиния: от 2 до 200 точек, контур — от 3");
            json shape = {classId, 0.0, 0.0, 0.0, 0.0, kind};
            double left = 1.0, right = 0.0, top = 1.0, bottom = 0.0;
            for (size_t i = 6; i < box.size(); i += 2)
            {
                const double x = std::clamp(box[i].get<double>(), 0.0, 1.0);
                const double y = std::clamp(box[i + 1].get<double>(), 0.0, 1.0);
                left = std::min(left, x);
                right = std::max(right, x);
                top = std::min(top, y);
                bottom = std::max(bottom, y);
                shape.push_back(x);
                shape.push_back(y);
            }
            // ровная горизонталь/вертикаль дала бы рамку нулевой толщины
            constexpr double kMinExtent = 0.01;
            if (right - left < kMinExtent)
            {
                left = std::clamp((left + right - kMinExtent) / 2, 0.0, 1.0 - kMinExtent);
                right = left + kMinExtent;
            }
            if (bottom - top < kMinExtent)
            {
                top = std::clamp((top + bottom - kMinExtent) / 2, 0.0, 1.0 - kMinExtent);
                bottom = top + kMinExtent;
            }
            shape[1] = (left + right) / 2;
            shape[2] = (top + bottom) / 2;
            shape[3] = right - left;
            shape[4] = bottom - top;
            boxes.push_back(std::move(shape));
            continue;
        }
        // рамка обрезается по границам кадра
        const double cx = box[1].get<double>(), cy = box[2].get<double>();
        const double halfW = box[3].get<double>() / 2, halfH = box[4].get<double>() / 2;
        const double left = std::clamp(cx - halfW, 0.0, 1.0);
        const double right = std::clamp(cx + halfW, 0.0, 1.0);
        const double top = std::clamp(cy - halfH, 0.0, 1.0);
        const double bottom = std::clamp(cy + halfH, 0.0, 1.0);
        if (!(right - left > 1e-4) || !(bottom - top > 1e-4))
            continue;
        boxes.push_back({classId, (left + right) / 2, (top + bottom) / 2,
                         right - left, bottom - top});
    }
    fs::create_directories(directory / "labels");
    writeBoxes(labels, boxes);
}

json DatasetStore::createVersion(const std::string& project, const json& options)
{
    const fs::path directory = projectDir(project);
    json info = readJson(directory / "project.json");
    const json classes = info.value("classes", json::array());
    if (classes.empty())
        throw ApiError(400, "в проекте нет классов");

    const std::string task = options.value("task", "detect");
    if (task != "detect" && task != "segment")
        throw ApiError(400, "task: detect или segment");
    const bool includeNull = options.value("include_null", true);
    const int validPercent = std::clamp(options.value("valid", 20), 1, 50);
    const int testPercent = std::clamp(options.value("test", 0), 0, 40);
    int imageSize = std::clamp(options.value("image_size", 640), 160, 1280);
    imageSize = (imageSize + 16) / 32 * 32;

    struct Sample
    {
        std::string name;
        json boxes;
    };
    std::vector<Sample> samples;
    size_t nullImages = 0;
    size_t contours = 0;                 // фигуры с настоящим контуром (3+ точки)
    size_t shapes = 0;
    std::vector<size_t> classCounts(classes.size(), 0);
    for (const auto& label : sortedFiles(directory / "labels", ".txt"))
    {
        const std::string image = fs::path(label).replace_extension(".jpg").string();
        if (!fs::exists(directory / "images" / image))
            continue;
        json boxes = readBoxes(directory / "labels" / label);
        if (boxes.empty() && !includeNull)
            continue;
        if (boxes.empty())
            ++nullImages;
        for (const auto& box : boxes)
        {
            const int classId = box[0].get<int>();
            if (classId >= 0 && classId < static_cast<int>(classCounts.size()))
                ++classCounts[classId];
            ++shapes;
            if (box.size() >= 6 + 3 * 2)
                ++contours;
        }
        samples.push_back({image, std::move(boxes)});
    }
    if (samples.size() < 2)
        throw ApiError(400, "нужно минимум 2 размеченных кадра");
    if (task == "segment" && contours == 0)
        throw ApiError(400, "для сегментации обведите объекты мультилинией: "
                            "в разметке нет ни одного контура");

    std::mt19937 generator(static_cast<uint32_t>(options.value("seed", 42)));
    std::shuffle(samples.begin(), samples.end(), generator);
    const size_t total = samples.size();
    size_t validCount = std::max<size_t>(1, std::lround(total * validPercent / 100.0));
    size_t testCount = static_cast<size_t>(std::lround(total * testPercent / 100.0));
    while (validCount + testCount >= total)
    {
        if (testCount > 0)
            --testCount;
        else
            --validCount;
    }
    const size_t trainCount = total - validCount - testCount;

    const int version = info.value("next_version", 1);
    info["next_version"] = version + 1;
    writeJson(directory / "project.json", info);

    const fs::path target = directory / "versions" / std::to_string(version);
    for (const char* split : {"train", "val", "test"})
    {
        fs::create_directories(target / "images" / split);
        fs::create_directories(target / "labels" / split);
    }
    for (size_t i = 0; i < total; ++i)
    {
        const char* split = i < trainCount ? "train"
                          : i < trainCount + validCount ? "val" : "test";
        const std::string label =
            fs::path(samples[i].name).replace_extension(".txt").string();
        linkOrCopy(directory / "images" / samples[i].name,
                   target / "images" / split / samples[i].name);
        writeBoxes(target / "labels" / split / label, samples[i].boxes,
                   task == "segment" ? LabelFormat::Segments : LabelFormat::Detection);
    }

    json names = json::array();
    std::string yaml = "# SeeSharp dataset: " + project + " v" +
                       std::to_string(version) + "\n"
                       "train: images/train\nval: images/val\n";
    if (testCount > 0)
        yaml += "test: images/test\n";
    yaml += "names:\n";
    for (size_t i = 0; i < classes.size(); ++i)
    {
        names.push_back(classes[i].value("name", ""));
        yaml += "  " + std::to_string(i) + ": " + json(names.back()).dump() + "\n";
    }
    {
        std::ofstream output(target / "data.yaml", std::ios::trunc);
        output << yaml;
    }

    const json augment = options.value("augment", json::object());
    json description = {
        {"id", version},
        {"project", project},
        {"created", static_cast<long long>(std::time(nullptr))},
        {"classes", names},
        {"class_counts", classCounts},
        {"images", total},
        {"null_images", nullImages},
        {"task", task},
        {"shapes", shapes},
        {"contours", contours},
        {"split", {{"train", trainCount}, {"valid", validCount}, {"test", testCount}}},
        {"image_size", imageSize},
        {"augment", {
            {"fliplr", augment.value("fliplr", true)},
            {"flipud", augment.value("flipud", false)},
            {"degrees", std::clamp(augment.value("degrees", 0.0), 0.0, 45.0)},
            {"brightness", std::clamp(augment.value("brightness", 0.4), 0.0, 0.9)},
            {"saturation", std::clamp(augment.value("saturation", 0.7), 0.0, 0.9)},
            {"mosaic", augment.value("mosaic", true)}}}};
    writeJson(target / "version.json", description);
    return description;
}

void DatasetStore::deleteVersion(const std::string& project, int version)
{
    fs::remove_all(versionDir(project, version));
}

DatasetStore::TarPlan DatasetStore::planTar(const fs::path& directory)
{
    TarPlan plan;
    std::error_code error;
    for (fs::recursive_directory_iterator it(directory, error), end; !error && it != end;
         it.increment(error))
    {
        if (!it->is_regular_file(error))
            continue;
        TarEntry entry;
        entry.path = it->path();
        entry.name = fs::relative(it->path(), directory).generic_string();
        entry.size = fs::file_size(it->path());
        if (entry.name.size() > 99)
            throw ApiError(500, "слишком длинный путь в архиве: " + entry.name);
        plan.entries.push_back(std::move(entry));
    }
    std::sort(plan.entries.begin(), plan.entries.end(),
              [](const TarEntry& a, const TarEntry& b) { return a.name < b.name; });
    plan.total = 1024;
    for (const auto& entry : plan.entries)
        plan.total += 512 + (entry.size + 511) / 512 * 512;
    return plan;
}

bool DatasetStore::writeTar(const TarPlan& plan, const ByteSink& sink)
{
    std::vector<char> buffer(64 * 1024);
    char header[512];
    const std::time_t now = std::time(nullptr);
    for (const auto& entry : plan.entries)
    {
        tarHeader(header, entry.name, entry.size, now);
        if (!sink(header, sizeof(header)))
            return false;
        std::ifstream input(entry.path, std::ios::binary);
        uint64_t remaining = entry.size;
        while (remaining > 0)
        {
            const size_t chunk = static_cast<size_t>(
                std::min<uint64_t>(remaining, buffer.size()));
            input.read(buffer.data(), static_cast<std::streamsize>(chunk));
            // файл укоротился после планирования: добиваем нулями, размер
            // архива уже объявлен в Content-Length
            const size_t got = static_cast<size_t>(input.gcount());
            if (got < chunk)
                std::memset(buffer.data() + got, 0, chunk - got);
            if (!sink(buffer.data(), chunk))
                return false;
            remaining -= chunk;
        }
        const size_t padding = static_cast<size_t>((512 - entry.size % 512) % 512);
        if (padding)
        {
            std::memset(header, 0, sizeof(header));
            if (!sink(header, padding))
                return false;
        }
    }
    std::memset(header, 0, sizeof(header));
    return sink(header, sizeof(header)) && sink(header, sizeof(header));
}
