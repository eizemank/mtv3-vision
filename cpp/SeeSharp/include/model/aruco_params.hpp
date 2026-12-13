#pragma once

#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>

#include "helper/draw_color.hpp"

struct ArucoParams
{
    std::string dictionary = "DICT_4X4_50";
    double markerLength = 0.05;
    double minArea = 0.0;
    double maxArea = 1.0e12;
    std::vector<int> allowedIds;
    cv::Scalar drawColor{0, 255, 0};  // BGR, цвет рамки маркера на кадре результата
    cv::Scalar textColor{255, 0, 0};  // BGR, цвет подписи "id=N"
};

// Цвет подписи по умолчанию: как раньше рисовал cv::aruco::drawDetectedMarkers —
// цвет рамки с переставленными синим и зелёным каналами, чтобы подпись не
// сливалась с рамкой. Для рамки по умолчанию (зелёной) это синий.
inline cv::Scalar arucoDefaultTextColor(const cv::Scalar& drawColor)
{
    return cv::Scalar(drawColor[1], drawColor[0], drawColor[2]);
}

inline void from_json(const nlohmann::json& json, ArucoParams& params)
{
    params.dictionary = json.value("dictionary", "DICT_4X4_50");
    params.markerLength = json.value("marker_length", 0.05);
    params.minArea = json.value("min_area", 0.0);
    params.maxArea = json.value("max_area", 1.0e12);
    params.allowedIds = json.value("allowed_ids", std::vector<int>{});
    params.drawColor = drawColorFromJson(json, params.drawColor);
    params.textColor = drawColorFromJson(json, arucoDefaultTextColor(params.drawColor),
                                         "text_color");
}
