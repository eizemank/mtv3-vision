#pragma once
// Цвета разметки по классам для нейросетевых режимов (классификация, YOLO и
// YOLO-seg). В секции детектора:
//   "class_colors": [ {"class": "cat", "label_color": "#ffffff",
//                      "box_color": "#00dc00", "contour_color": "#ff8000"} ]
// "class" — название класса, как в подписи на кадре, либо его номер. Класс без
// записи и цвет без ключа рисуются цветом по умолчанию.

#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>

#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>

#include "helper/draw_color.hpp"

struct ClassColors
{
    std::optional<cv::Scalar> label;     // подпись (название и уверенность)
    std::optional<cv::Scalar> box;       // рамка
    std::optional<cv::Scalar> contour;   // маска и контур (сегментация)
};

using ClassColorMap = std::unordered_map<std::string, ClassColors>;

inline ClassColorMap classColorsFromJson(const nlohmann::json& section)
{
    ClassColorMap colors;
    if (!section.contains("class_colors"))
        return colors;
    const auto& list = section.at("class_colors");
    if (!list.is_array())
        throw std::invalid_argument("class_colors must be a list");
    for (const auto& item : list)
    {
        if (!item.is_object() || !item.contains("class"))
            throw std::invalid_argument("class_colors entries must contain \"class\"");
        const auto& name = item.at("class");
        const std::string key = name.is_string() ? name.get<std::string>() : name.dump();
        if (key.empty())
            continue;                    // строка добавлена в форме, но класс не указан
        ClassColors entry;
        if (item.contains("label_color"))
            entry.label = drawColorFromJson(item, {}, "label_color");
        if (item.contains("box_color"))
            entry.box = drawColorFromJson(item, {}, "box_color");
        if (item.contains(CONTOUR_COLOR_KEY))
            entry.contour = drawColorFromJson(item, {}, CONTOUR_COLOR_KEY);
        colors[key] = entry;
    }
    return colors;
}

// Ищет запись по названию класса, затем по его номеру
inline const ClassColors* findClassColors(const ClassColorMap& colors,
                                          const std::string& label, int classId)
{
    if (colors.empty())
        return nullptr;
    auto found = colors.find(label);
    if (found == colors.end())
        found = colors.find(std::to_string(classId));
    return found == colors.end() ? nullptr : &found->second;
}
