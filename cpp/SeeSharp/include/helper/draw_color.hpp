#pragma once
// Цвет разметки детектора на кадре результата: параметр draw_color в секции
// детектора (у blobs — draw_color и contour_color в каждом цветовом шаблоне),
// строка "#RRGGBB" (так его отдаёт выбор цвета в веб-интерфейсе).

#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>

constexpr const char* DRAW_COLOR_KEY = "draw_color";
constexpr const char* CONTOUR_COLOR_KEY = "contour_color";

// Возвращает цвет в порядке OpenCV (BGR). Без ключа — значение по умолчанию;
// неверная запись — исключение, чтобы /apply вернул понятную ошибку.
inline cv::Scalar drawColorFromJson(const nlohmann::json& section,
                                    const cv::Scalar& defaultColor,
                                    const char* key = DRAW_COLOR_KEY)
{
    if (!section.contains(key))
        return defaultColor;
    const auto& value = section.at(key);
    const std::string text = value.is_string() ? value.get<std::string>() : "";
    if (text.size() != 7 || text[0] != '#' ||
        text.find_first_not_of("0123456789abcdefABCDEF", 1) != std::string::npos)
        throw std::invalid_argument(std::string(key) + " must be a string like \"#00ff00\"");
    const unsigned long rgb = std::stoul(text.substr(1), nullptr, 16);
    return cv::Scalar(rgb & 0xFF, (rgb >> 8) & 0xFF, (rgb >> 16) & 0xFF);
}
