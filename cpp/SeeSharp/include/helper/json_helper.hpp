#pragma once

#include <algorithm>
#include <stdexcept>

#include <nlohmann/json.hpp>
#include "config/config_keys.hpp"
#include "helper/draw_color.hpp"
#include "helper/param_check.hpp"
#include "model/blob_detection/blob_params.hpp"
#include "model/circle_params.hpp"
#include "model/general_params.hpp"
#include "model/line_params.hpp"

inline void from_json(const nlohmann::json& j, CriterionParams& p)
{
    j.at("min").get_to(p.min);
    j.at("max").get_to(p.max);
    j.at("goal").get_to(p.goal);
    j.at("weight").get_to(p.weight);
}

inline void from_json(const nlohmann::json& j, NodeSettings& p)
{
    j.at("id").get_to(p.id);
    j.at("blob_id").get_to(p.blobColorPatternIds);
    j.at(ConfigKeys::THRESHOLD).get_to(p.threshold);
    j.at(ConfigKeys::WEIGHT).get_to(p.weight);
    j.at("size").get_to(p.size);
    j.at("circularity").get_to(p.circularity);
    j.at("inertia").get_to(p.inertia);
    j.at("convexity").get_to(p.convexity);
    j.at("angle").get_to(p.angle);
}

inline void from_json(const nlohmann::json& j, LinkSettings& p)
{
    j.at("id").get_to(p.id);
    j.at(ConfigKeys::THRESHOLD).get_to(p.threshold);
    j.at(ConfigKeys::WEIGHT).get_to(p.weight);
    j.at("length_absolute").get_to(p.lengthAbsolute);
    j.at("length_relative").get_to(p.lengthRelative);
    j.at("angle_absolute").get_to(p.angleAbsolute);
    j.at("angle_relative").get_to(p.angleRelative);
}

// TODO (DD): Move strings to constants
inline void from_json(const nlohmann::json& j, OneColorBlobParams& p)
{
    j.at("id").get_to(p.id);
    p.enabled = j.value("enabled", true);
    j.at("min_area").get_to(p.minArea);
    j.at("max_area").get_to(p.maxArea);
    j.at("min_width").get_to(p.minWidth);
    j.at("min_height").get_to(p.minHeight);
    j.at("min_circularity").get_to(p.minCircularity);
    j.at("max_circularity").get_to(p.maxCircularity);
    j.at("min_inertia").get_to(p.minInertia);
    j.at("max_inertia").get_to(p.maxInertia);
    j.at("min_convexity").get_to(p.minConvexity);
    j.at("max_convexity").get_to(p.maxConvexity);
    p.minVertices = j.value("min_vertices", 0);
    p.maxVertices = j.value("max_vertices", 0);
    p.polygonApproximation = j.value("polygon_approximation", 0.02);
    requireRange("blob_detection.one_color_patterns.polygon_approximation",
                 p.polygonApproximation, 0, 1);
    requireRange("blob_detection.one_color_patterns.min_area", p.minArea, 0, 1.0e12);
    requireRange("blob_detection.one_color_patterns.max_area", p.maxArea, 0, 1.0e12);
    p.drawColor = drawColorFromJson(j, p.drawColor);
    p.contourColor = drawColorFromJson(j, p.contourColor, CONTOUR_COLOR_KEY);

    p.colorModel = blob_color::parse(j.value("color_model", std::string("YCrCb")));
    const auto& lower = j.at("lower_range");
    const auto& upper = j.at("upper_range");
    const int count = blob_color::channels(p.colorModel);
    if (!lower.is_array() || !upper.is_array() || lower.size() != count || upper.size() != count)
        throw std::invalid_argument("Blob color range channel count does not match color_model");
    p.lowerRange = p.upperRange = cv::Scalar(0,0,0,0);
    for (int i=0;i<count;++i) {
        const double lo=lower.at(i).get<double>(), hi=upper.at(i).get<double>();
        const double max=blob_color::maximum(p.colorModel,i);
        if (!std::isfinite(lo)||!std::isfinite(hi)||lo<0||hi<0||lo>max||hi>max||
            (lo>hi && !(i==0 && blob_color::hueModel(p.colorModel))))
            throw std::invalid_argument("Invalid blob color channel interval");
        p.lowerRange[i]=lo;p.upperRange[i]=hi;
    }
}

inline void from_json(const nlohmann::json& j, MultiColorBlobParams& p)
{
    j.at("id").get_to(p.id);
    j.at("overall_threshold").get_to(p.overallThreshold);

    p.sizeMeasure = sizeMeasureFromString(j.at("size_measure").get<std::string>());

    j.at("nodes").get_to(p.nodes);
    j.at("links").get_to(p.links);
    if (p.nodes.empty() || p.nodes.size() > 5)
        throw std::invalid_argument("A composite object must contain from 1 to 5 primitives");
}

inline void from_json(const nlohmann::json& j, BlobParams& p)
{
    j.at(ConfigKeys::ENABLE_ONE_COLOR_DETECTION).get_to(p.enableOneColorDetection);
    j.at(ConfigKeys::ENABLE_MULTICOLOR_DETECTION).get_to(p.enableMultiColorDetection);
    p.maxCompositeObjects = std::clamp(j.value("max_composite_objects", 5), 1, 5);
    j.at(ConfigKeys::ONE_COLOR_BLOB_PATTERNS_CONFIG_ID).get_to(p.oneColorBlobParams);
    j.at(ConfigKeys::MULTICOLOR_BLOB_PATTERNS_CONFIG_ID).get_to(p.multiColorBlobParams);
}

inline void from_json(const nlohmann::json& j, LineParams& p)
{
    j.at(ConfigKeys::CANNY_THRESHOLD1).get_to(p.cannyThreshold1);
    j.at(ConfigKeys::CANNY_THRESHOLD2).get_to(p.cannyThreshold2);
    j.at(ConfigKeys::CANNY_APERTURE_SIZE).get_to(p.apertureSize);
    j.at(ConfigKeys::CANNY_USE_L2_GRADIENT).get_to(p.useL2Gradient);

    j.at(ConfigKeys::HOUGH_RHO).get_to(p.rho);
    j.at(ConfigKeys::HOUGH_THETA).get_to(p.theta);
    j.at(ConfigKeys::HOUGH_THRESHOLD).get_to(p.threshold);
    j.at(ConfigKeys::HOUGH_MIN_LINE_LENGTH).get_to(p.minLineLength);
    j.at(ConfigKeys::HOUGH_MAX_LINE_GAP).get_to(p.maxLineGap);
    p.minAngle = j.value("min_angle", -180.0);
    p.maxAngle = j.value("max_angle", 180.0);
    p.roiX = j.value("roi_x", 0.0);
    p.roiY = j.value("roi_y", 0.0);
    p.roiWidth = j.value("roi_width", 1.0);
    p.roiHeight = j.value("roi_height", 1.0);
    p.maxLines = j.value("max_lines", 100);
    p.drawColor = drawColorFromJson(j, p.drawColor);

    // cv::Canny / cv::HoughLinesP проверяют аргументы через CV_Assert и
    // бросают исключение из потока обработки кадров -> падение процесса.
    // Проверяем здесь, чтобы /apply вернул понятную ошибку, а старый
    // процессор остался работать.
    if (p.apertureSize != 3 && p.apertureSize != 5 && p.apertureSize != 7)
        throw std::invalid_argument(
            "line_detection.canny_aperture_size must be 3, 5 or 7");
    // Накопитель Хафа имеет размер (pi/theta) x (2*(ширина+высота)/rho): слишком
    // крупный шаг даёт пустой накопитель и выход за границы памяти, слишком
    // мелкий — гигабайты памяти.
    requireRange("line_detection.hough_rho", p.rho, 0.5, 100.0);
    requireRange("line_detection.hough_theta", p.theta, 0.001, 1.5708);
    requireRange("line_detection.hough_threshold", p.threshold, 1, 1000000);
    requireRange("line_detection.canny_threshold1", p.cannyThreshold1, 0, 100000);
    requireRange("line_detection.canny_threshold2", p.cannyThreshold2, 0, 100000);
    requireRange("line_detection.hough_min_line_length", p.minLineLength, 0, 100000);
    requireRange("line_detection.hough_max_line_gap", p.maxLineGap, 0, 100000);
    requireRange("line_detection.min_angle", p.minAngle, -180, 180);
    requireRange("line_detection.max_angle", p.maxAngle, -180, 180);
    requireRange("line_detection.max_lines", p.maxLines, 0, 10000);
    if (p.roiWidth <= 0.0 || p.roiHeight <= 0.0 || p.roiX < 0.0 || p.roiY < 0.0 ||
        p.roiX >= 1.0 || p.roiY >= 1.0 || p.roiWidth > 1.0 || p.roiHeight > 1.0)
        throw std::invalid_argument(
            "line_detection.roi_* must be fractions of the frame: x,y in [0,1), width,height in (0,1]");
}

inline void from_json(const nlohmann::json& j, CircleParams& p)
{
    j.at(ConfigKeys::HOUGH_PARAM1).get_to(p.houghParam1);
    j.at(ConfigKeys::HOUGH_PARAM2).get_to(p.houghParam2);
    j.at(ConfigKeys::MIN_RADIUS).get_to(p.minRadius);
    j.at(ConfigKeys::MAX_RADIUS).get_to(p.maxRadius);
    j.at(ConfigKeys::DISTANCE).get_to(p.distance);
    p.drawColor = drawColorFromJson(j, p.drawColor);

    // cv::HoughCircles требует положительные пороги и расстояние (CV_Assert)
    requireRange("circle_detection.hough_param1", p.houghParam1, 1, 100000);
    requireRange("circle_detection.hough_param2", p.houghParam2, 1, 100000);
    requireRange("circle_detection.distance", p.distance, 1, 100000);
    requireRange("circle_detection.min_radius", p.minRadius, 0, 100000);
    requireRange("circle_detection.max_radius", p.maxRadius, 0, 100000);
}

inline void parseImageCorrection(const nlohmann::json& j, GeneralParams& p)
{
    p.exposureEv = j.value("exposure_ev", 0.0);
    p.contrast = j.value("contrast", 1.0);
    p.brightness = j.value("brightness", 0.0);
    p.colorPreset = j.value("color_preset", "natural");
    if (p.colorPreset != "natural" && p.colorPreset != "warm" && p.colorPreset != "cool" &&
        p.colorPreset != "grayscale" && p.colorPreset != "sepia" && p.colorPreset != "negative")
        throw std::invalid_argument("Unknown general_params.color_preset: " + p.colorPreset);
    const auto whiteBalance = j.value(
        "white_balance_bgr", std::vector<double>{1.0, 1.0, 1.0});
    if (whiteBalance.size() != 3)
        throw std::invalid_argument("white_balance_bgr must contain 3 gains");
    p.whiteBalanceBlue = whiteBalance[0];
    p.whiteBalanceGreen = whiteBalance[1];
    p.whiteBalanceRed = whiteBalance[2];
    requireRange("general_params.exposure_ev", p.exposureEv, -10, 10);
    requireRange("general_params.contrast", p.contrast, 0, 100);
    requireRange("general_params.brightness", p.brightness, -255, 255);
    for (double gain : whiteBalance)
        requireRange("general_params.white_balance_bgr", gain, 0, 100);
}

inline void from_json(const nlohmann::json& j, GeneralParams& p)
{
    j.at(ConfigKeys::DEBUG_MODE).get_to(p.debugMode);
    p.processingType = processingTypeFromString(j.at(ConfigKeys::PROCESSING_MODE).get<std::string>());
    p.cameraRotation = j.value("camera_rotation", 0);
    parseImageCorrection(j, p);
    if (p.cameraRotation != 0 && p.cameraRotation != 90 &&
        p.cameraRotation != 180 && p.cameraRotation != 270)
        throw std::invalid_argument(
            "general_params.camera_rotation must be 0, 90, 180 or 270");
}
