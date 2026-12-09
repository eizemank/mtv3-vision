#pragma once

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "helper/class_colors.hpp"
#include "helper/param_check.hpp"

struct YoloParams
{
    std::string modelOnnx = "yolo11n.onnx";
    std::string modelRknn = "yolo11n.rknn";
    std::string classNamesFile = "coco.names";
    std::vector<std::string> classNames;
    int inputWidth = 640;
    int inputHeight = 640;
    float confidenceThreshold = 0.35f;
    float nmsThreshold = 0.45f;
    int maxObjects = 10;
    std::string outputLayout = "channels_first";
    int outputAttributes = 84;
    bool outputHasObjectness = false;
    int maskCoefficients = 0;            // YOLO-seg: 32; 0 — модель детекции
    ClassColorMap classColors;           // цвета подписи, рамки и маски по классам
};

inline void from_json(const nlohmann::json& json, YoloParams& params)
{
    params.modelOnnx = json.value("model_onnx", "yolo11n.onnx");
    params.modelRknn = json.value("model_rknn", "yolo11n.rknn");
    params.classNamesFile = json.value("class_names_file", "coco.names");
    params.classNames = json.value("class_names", std::vector<std::string>{});
    params.inputWidth = json.value("input_width", 640);
    params.inputHeight = json.value("input_height", 640);
    params.confidenceThreshold = json.value("confidence_threshold", 0.35f);
    params.nmsThreshold = json.value("nms_threshold", 0.45f);
    params.maxObjects = json.value("max_objects", 10);
    params.outputLayout = json.value("output_layout", "channels_first");
    params.outputAttributes = json.value("output_attributes", 84);
    params.outputHasObjectness = json.value("output_has_objectness", false);
    params.maskCoefficients = json.value("mask_coefficients", 0);
    params.classColors = classColorsFromJson(json);

    requireRange("object_detection.input_width", params.inputWidth, 32, 4096);
    requireRange("object_detection.input_height", params.inputHeight, 32, 4096);
    requireRange("object_detection.confidence_threshold", params.confidenceThreshold, 0, 1);
    requireRange("object_detection.nms_threshold", params.nmsThreshold, 0, 1);
    requireRange("object_detection.max_objects", params.maxObjects, 0, 10000);
    requireRange("object_detection.output_attributes", params.outputAttributes, 5, 100000);
    requireRange("object_detection.mask_coefficients", params.maskCoefficients, 0, 1024);
}
