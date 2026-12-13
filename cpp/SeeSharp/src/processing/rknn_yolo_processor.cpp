#include "processing/rknn_yolo_processor.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <opencv2/imgproc.hpp>
#include <rknn_api.h>

#include "processing/yolo_mask.hpp"

namespace
{
float intersectionOverUnion(const cv::Rect& first, const cv::Rect& second)
{
    const cv::Rect intersection = first & second;
    const float intersectionArea = static_cast<float>(intersection.area());
    const float unionArea = static_cast<float>(first.area() + second.area()) -
                            intersectionArea;
    return unionArea > 0.0f ? intersectionArea / unionArea : 0.0f;
}

std::vector<int> nonMaximumSuppression(const std::vector<cv::Rect>& boxes,
                                       const std::vector<float>& scores,
                                       const std::vector<int>& classIds,
                                       float threshold, int limit)
{
    std::vector<int> order(boxes.size());
    for (size_t index = 0; index < order.size(); ++index)
        order[index] = static_cast<int>(index);
    std::sort(order.begin(), order.end(), [&](int first, int second) {
        return scores[first] > scores[second];
    });

    std::vector<int> kept;
    for (int candidate : order)
    {
        bool suppressed = false;
        for (int selected : kept)
        {
            if (classIds[candidate] == classIds[selected] &&
                intersectionOverUnion(boxes[candidate], boxes[selected]) > threshold)
            {
                suppressed = true;
                break;
            }
        }
        if (!suppressed)
        {
            kept.push_back(candidate);
            if (static_cast<int>(kept.size()) >= limit)
                break;
        }
    }
    return kept;
}
}

RknnYoloProcessor::RknnYoloProcessor(const YoloParams& params) : params_(params)
{
    if (!params_.classNamesFile.empty())
    {
        std::ifstream labels(params_.classNamesFile);
        if (!labels)
            throw std::runtime_error("RknnYoloProcessor: can't load " +
                                     params_.classNamesFile);
        std::string label;
        while (std::getline(labels, label))
            if (!label.empty())
                params_.classNames.push_back(label);
    }
    params_.maxObjects = std::max(1, std::min(params_.maxObjects, 100));
    params_.maskCoefficients = std::max(0, params_.maskCoefficients);
    const int minimumAttributes =
        (params_.outputHasObjectness ? 6 : 5) + params_.maskCoefficients;
    if (params_.outputAttributes < minimumAttributes)
        throw std::runtime_error("RknnYoloProcessor: too few output attributes");
    // Форма предлагает channels_first и channels_last; predictions_first —
    // прежнее название channels_last ([1, рамки, атрибуты]) из старых конфигов.
    if (params_.outputLayout != "channels_first" &&
        params_.outputLayout != "channels_last" &&
        params_.outputLayout != "predictions_first")
        throw std::runtime_error("RknnYoloProcessor: output_layout must be "
                                 "channels_first or channels_last: " + params_.outputLayout);
    if (!loadModel())
        throw std::runtime_error(
            "RknnYoloProcessor: can't load " + params_.modelRknn +
            (params_.maskCoefficients > 0
                 ? " (segmentation: expected predictions + mask prototypes outputs)"
                 : " (detection: expected one output tensor)"));
}

RknnYoloProcessor::~RknnYoloProcessor()
{
    if (context_)
        rknn_destroy(static_cast<rknn_context>(context_));
}

bool RknnYoloProcessor::loadModel()
{
    FILE* file = fopen(params_.modelRknn.c_str(), "rb");
    if (!file)
        return false;
    fseek(file, 0, SEEK_END);
    const long modelSize = ftell(file);
    fseek(file, 0, SEEK_SET);
    if (modelSize <= 0)
    {
        fclose(file);
        return false;
    }
    std::vector<uint8_t> model(static_cast<size_t>(modelSize));
    const bool readOk = fread(model.data(), 1, model.size(), file) == model.size();
    fclose(file);
    if (!readOk)
        return false;

    rknn_context context = 0;
    if (rknn_init(&context, model.data(), model.size(), 0) != RKNN_SUCC)
        return false;
    context_ = context;

    const auto fail = [&] {
        rknn_destroy(context);
        context_ = 0;
        return false;
    };
    const bool segmentation = params_.maskCoefficients > 0;
    rknn_input_output_num io{};
    if (rknn_query(context, RKNN_QUERY_IN_OUT_NUM, &io, sizeof(io)) != RKNN_SUCC ||
        io.n_input != 1 || io.n_output != (segmentation ? 2u : 1u))
        return fail();
    outputCount_ = io.n_output;

    // Прототипы масок YOLO-seg: [1, K, H/4, W/4]. Выход опознаётся по числу
    // элементов — порядок выходов и запись dims в RKNN Toolkit 1.x не
    // гарантированы.
    maskHeight_ = params_.inputHeight / 4;
    maskWidth_ = params_.inputWidth / 4;
    const uint32_t prototypeElements = static_cast<uint32_t>(
        params_.maskCoefficients * maskHeight_ * maskWidth_);
    bool prototypesFound = false;
    uint32_t predictionElements = 0;
    for (uint32_t index = 0; index < io.n_output; ++index)
    {
        rknn_tensor_attr output{};
        output.index = index;
        if (rknn_query(context, RKNN_QUERY_OUTPUT_ATTR, &output, sizeof(output)) !=
            RKNN_SUCC)
            return fail();
        if (segmentation && !prototypesFound && output.n_elems == prototypeElements)
        {
            prototypesFound = true;
            prototypeOutput_ = index;
            prototypesChannelsLast_ = output.fmt == RKNN_TENSOR_NHWC;
        }
        else
        {
            predictionOutput_ = index;
            predictionElements = output.n_elems;
        }
    }
    if (segmentation && !prototypesFound)
        return fail();
    if (predictionElements < static_cast<uint32_t>(params_.outputAttributes))
        return fail();
    return true;
}

bool RknnYoloProcessor::infer(const cv::Mat& rgb, std::vector<float>& predictions,
                              std::vector<float>& prototypes)
{
    rknn_input input{};
    input.index = 0;
    input.type = RKNN_TENSOR_UINT8;
    input.fmt = RKNN_TENSOR_NHWC;
    input.size = rgb.total() * rgb.elemSize();
    input.buf = const_cast<uint8_t*>(rgb.ptr<uint8_t>());
    if (rknn_inputs_set(static_cast<rknn_context>(context_), 1, &input) != RKNN_SUCC ||
        rknn_run(static_cast<rknn_context>(context_), nullptr) != RKNN_SUCC)
        return false;

    rknn_output outputs[2]{};
    for (uint32_t index = 0; index < outputCount_; ++index)
    {
        outputs[index].index = index;
        outputs[index].want_float = 1;   // деквантование выполняет librknn_api
    }
    if (rknn_outputs_get(static_cast<rknn_context>(context_), outputCount_, outputs,
                         nullptr) != RKNN_SUCC)
        return false;
    const auto copy = [&](uint32_t index, std::vector<float>& target) {
        const float* values = static_cast<const float*>(outputs[index].buf);
        target.assign(values, values + outputs[index].size / sizeof(float));
    };
    copy(predictionOutput_, predictions);
    if (outputCount_ > 1)
        copy(prototypeOutput_, prototypes);
    rknn_outputs_release(static_cast<rknn_context>(context_), outputCount_, outputs);
    return true;
}

std::pair<cv::Mat, std::vector<BlobMetaData>> RknnYoloProcessor::process(cv::Mat& frame)
{
    cv::Mat result = frame.clone();
    const float scale = std::min(static_cast<float>(params_.inputWidth) / frame.cols,
                                 static_cast<float>(params_.inputHeight) / frame.rows);
    const int resizedWidth = std::max(1, cvRound(frame.cols * scale));
    const int resizedHeight = std::max(1, cvRound(frame.rows * scale));
    const int padX = (params_.inputWidth - resizedWidth) / 2;
    const int padY = (params_.inputHeight - resizedHeight) / 2;
    cv::Mat resized, letterbox(params_.inputHeight, params_.inputWidth,
                               CV_8UC3, cv::Scalar(114, 114, 114));
    cv::resize(frame, resized, {resizedWidth, resizedHeight});
    resized.copyTo(letterbox(cv::Rect(padX, padY, resizedWidth, resizedHeight)));
    cv::cvtColor(letterbox, letterbox, cv::COLOR_BGR2RGB);

    std::vector<float> output;
    std::vector<float> prototypeValues;
    const int attributes = params_.outputAttributes;
    if (!infer(letterbox, output, prototypeValues) || output.empty() ||
        output.size() % static_cast<size_t>(attributes) != 0)
        throw std::runtime_error("RknnYoloProcessor: unexpected output tensor size");
    const int maskCount = params_.maskCoefficients;
    const int classEnd = attributes - maskCount;     // дальше — коэффициенты маски
    cv::Mat prototypes;                              // K x (maskH*maskW)
    if (maskCount > 0)
    {
        const size_t cells = static_cast<size_t>(maskHeight_) * maskWidth_;
        if (prototypeValues.size() != cells * maskCount)
            throw std::runtime_error("RknnYoloProcessor: unexpected prototype tensor size");
        if (prototypesChannelsLast_)
        {
            // NHWC [H*W, K] -> [K, H*W]
            cv::transpose(cv::Mat(static_cast<int>(cells), maskCount, CV_32F,
                                  prototypeValues.data()), prototypes);
        }
        else
            prototypes = cv::Mat(maskCount, static_cast<int>(cells), CV_32F,
                                 prototypeValues.data());
    }
    const int predictions = static_cast<int>(output.size() / attributes);
    auto value = [&](int prediction, int attribute) -> float {
        if (params_.outputLayout == "channels_first")
            return output[static_cast<size_t>(attribute) * predictions + prediction];
        return output[static_cast<size_t>(prediction) * attributes + attribute];
    };

    std::vector<cv::Rect> boxes;
    std::vector<float> scores;
    std::vector<int> classIds;
    std::vector<int> sources;            // номер предсказания: коэффициенты маски
    for (int prediction = 0; prediction < predictions; ++prediction)
    {
        const int classOffset = params_.outputHasObjectness ? 5 : 4;
        const float objectness = params_.outputHasObjectness
                                     ? value(prediction, 4) : 1.0f;
        int classId = 0;
        float score = value(prediction, classOffset) * objectness;
        for (int attribute = classOffset + 1; attribute < classEnd; ++attribute)
        {
            const float candidate = value(prediction, attribute) * objectness;
            if (candidate > score)
            {
                score = candidate;
                classId = attribute - classOffset;
            }
        }
        if (score < params_.confidenceThreshold)
            continue;
        const float centerX = (value(prediction, 0) - padX) / scale;
        const float centerY = (value(prediction, 1) - padY) / scale;
        const float width = value(prediction, 2) / scale;
        const float height = value(prediction, 3) / scale;
        cv::Rect box(cvRound(centerX - width * 0.5f),
                     cvRound(centerY - height * 0.5f),
                     cvRound(width), cvRound(height));
        box &= cv::Rect(0, 0, frame.cols, frame.rows);
        if (!box.empty())
        {
            boxes.push_back(box);
            scores.push_back(score);
            classIds.push_back(classId);
            sources.push_back(prediction);
        }
    }
    const YoloLetterbox geometry{params_.inputWidth, params_.inputHeight, scale,
                                 padX, padY};

    const std::vector<int> kept = nonMaximumSuppression(
        boxes, scores, classIds, params_.nmsThreshold, params_.maxObjects);
    std::vector<BlobMetaData> metadata;
    for (int index : kept)
    {
        const cv::Rect& box = boxes[index];
        const int classId = classIds[index];
        const std::string label = classId < static_cast<int>(params_.classNames.size())
                                      ? params_.classNames[classId]
                                      : "class" + std::to_string(classId);
        BlobMetaData item;
        cv::Scalar color(0, 220, 0);         // маска и контур
        if (maskCount > 0)
            color = yoloMaskColor(classId);
        // Цвета класса из class_colors; без записи — цвет по умолчанию
        cv::Scalar boxColor = color, labelColor = color;
        if (const ClassColors* custom = findClassColors(params_.classColors, label, classId))
        {
            boxColor = custom->box.value_or(color);
            labelColor = custom->label.value_or(color);
            color = custom->contour.value_or(color);
        }
        if (maskCount > 0)
        {
            std::vector<float> coefficients(static_cast<size_t>(maskCount));
            for (int mask = 0; mask < maskCount; ++mask)
                coefficients[mask] = value(sources[index], classEnd + mask);
            item.points = drawYoloMask(prototypes, maskHeight_, maskWidth_,
                                       coefficients.data(), box, geometry, color, result);
        }
        cv::rectangle(result, box, boxColor, maskCount > 0 ? 1 : 2);
        cv::putText(result, label + " " + cv::format("%.2f", scores[index]),
                    {box.x, std::max(18, box.y)}, cv::FONT_HERSHEY_SIMPLEX,
                    0.55, labelColor, 2);
        item.id = classId;
        item.center = {box.x + box.width * 0.5f, box.y + box.height * 0.5f};
        item.area = scores[index];
        item.confidence = scores[index];
        item.boundingBox = box;
        metadata.push_back(item);
    }
    return {result, metadata};
}
