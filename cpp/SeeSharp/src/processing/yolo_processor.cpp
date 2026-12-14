#include "processing/yolo_processor.hpp"
#include "processing/detection_label.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

#include <opencv2/imgproc.hpp>

#include "processing/yolo_mask.hpp"

YoloProcessor::YoloProcessor(const YoloParams& params) : params_(params)
{
    if (!params_.classNamesFile.empty())
    {
        // Метки нужны только для подписей: без файла детектор работает,
        // объекты подписываются номером класса
        std::ifstream labels(params_.classNamesFile);
        if (!labels)
            std::cerr << "YoloProcessor: class names file " << params_.classNamesFile
                      << " not found, using class numbers" << std::endl;
        std::string label;
        while (std::getline(labels, label))
            if (!label.empty())
                params_.classNames.push_back(label);
    }
    params_.maxObjects = std::clamp(params_.maxObjects, 1, 100);
    // readNetFromONNX на отсутствующем файле бросает невнятный cv::Exception
    if (!std::filesystem::is_regular_file(params_.modelOnnx))
        throw std::runtime_error("YoloProcessor: model " + params_.modelOnnx +
            " not found (download: cmake --build . --target download_yolo11n, "
            "then install yolo11n.onnx and coco.names next to config.json)");
    net_ = cv::dnn::readNetFromONNX(params_.modelOnnx);
    if (net_.empty())
        throw std::runtime_error("YoloProcessor: can't load " + params_.modelOnnx);
    // Модель сегментации (YOLO-seg) имеет второй выход — прототипы масок
    outputNames_ = net_.getUnconnectedOutLayersNames();

    // Модель ONNX обычно экспортирована под один размер входа. С другим размером
    // OpenCV бросает исключение на первом кадре, уже в потоке обработки, поэтому
    // размер проверяется здесь пробным прогоном: /apply вернёт понятную ошибку,
    // а прежний детектор продолжит работать.
    try
    {
        const int shape[] = {1, 3, params_.inputHeight, params_.inputWidth};
        net_.setInput(cv::Mat(4, shape, CV_32F, cv::Scalar(0)));
        std::vector<cv::Mat> outputs;
        net_.forward(outputs, outputNames_);
    }
    catch (const cv::Exception&)
    {
        throw std::runtime_error(
            "YoloProcessor: model " + params_.modelOnnx + " does not accept input " +
            std::to_string(params_.inputWidth) + "x" + std::to_string(params_.inputHeight) +
            "; set input_width/input_height to the size the model was exported with "
            "(640x640 for the stock yolo11n.onnx) or re-export the model for the new size");
    }
}

std::pair<cv::Mat, std::vector<BlobMetaData>> YoloProcessor::process(cv::Mat& frame)
{
    cv::Mat result = frame.clone();
    const float scale = std::min(
        static_cast<float>(params_.inputWidth) / frame.cols,
        static_cast<float>(params_.inputHeight) / frame.rows);
    const int resizedWidth = std::max(1, cvRound(frame.cols * scale));
    const int resizedHeight = std::max(1, cvRound(frame.rows * scale));
    const int padX = (params_.inputWidth - resizedWidth) / 2;
    const int padY = (params_.inputHeight - resizedHeight) / 2;
    cv::Mat resized, letterbox(params_.inputHeight, params_.inputWidth,
                               CV_8UC3, cv::Scalar(114, 114, 114));
    cv::resize(frame, resized, {resizedWidth, resizedHeight});
    resized.copyTo(letterbox(cv::Rect(padX, padY, resizedWidth, resizedHeight)));

    net_.setInput(cv::dnn::blobFromImage(letterbox, 1.0 / 255.0,
                                         {params_.inputWidth, params_.inputHeight},
                                         cv::Scalar(), true, false));
    std::vector<cv::Mat> outputs;
    net_.forward(outputs, outputNames_);
    cv::Mat output;                      // [1, A, N] или [1, N, A]
    cv::Mat prototypes;                  // [1, K, maskH, maskW] — только YOLO-seg
    for (const cv::Mat& tensor : outputs)
    {
        if (tensor.dims == 3 && output.empty())
            output = tensor;
        else if (tensor.dims == 4 && prototypes.empty())
            prototypes = tensor;
    }
    if (output.empty())
        throw std::runtime_error("YoloProcessor: expected a 3D detection tensor");

    const int first = output.size[1];
    const int second = output.size[2];
    const bool channelsFirst = first < second;
    const int attributes = channelsFirst ? first : second;
    const int predictions = channelsFirst ? second : first;
    const int maskCount = prototypes.empty() ? 0 : prototypes.size[1];
    // Раскладку и число атрибутов даёт сам тензор (output_layout и
    // output_attributes нужны только RKNN). Отдельную оценку objectness
    // (YOLOv5) по форме тензора не отличить от класса — её задаёт конфиг.
    const int classOffset = params_.outputHasObjectness ? 5 : 4;
    const int classCount = attributes - classOffset - maskCount;
    if (classCount < 1)
        throw std::runtime_error("YoloProcessor: invalid output attributes");
    if (channelsFirst)
    {
        cv::Mat predictionsMatrixChannels(attributes, predictions, CV_32F,
                                           output.ptr<float>());
        cv::Mat predictionsMatrix;
        cv::transpose(predictionsMatrixChannels, predictionsMatrix);
        output = predictionsMatrix;
    }
    else
    {
        output = cv::Mat(predictions, attributes, CV_32F, output.ptr<float>()).clone();
    }

    std::vector<cv::Rect> boxes;
    std::vector<float> scores;
    std::vector<int> classIds;
    std::vector<int> rows;               // строка предсказания: коэффициенты маски
    for (int row = 0; row < output.rows; ++row)
    {
        const float* values = output.ptr<float>(row);
        cv::Mat classScores(1, classCount, CV_32F,
                            const_cast<float*>(values + classOffset));
        cv::Point classIdPoint;
        double score;
        cv::minMaxLoc(classScores, nullptr, &score, nullptr, &classIdPoint);
        if (params_.outputHasObjectness)
            score *= values[4];
        if (score < params_.confidenceThreshold)
            continue;
        const float cx = (values[0] - padX) / scale;
        const float cy = (values[1] - padY) / scale;
        const float width = values[2] / scale;
        const float height = values[3] / scale;
        cv::Rect box(cvRound(cx - width * 0.5f), cvRound(cy - height * 0.5f),
                     cvRound(width), cvRound(height));
        box &= cv::Rect(0, 0, frame.cols, frame.rows);
        if (box.empty())
            continue;
        boxes.push_back(box);
        scores.push_back(static_cast<float>(score));
        classIds.push_back(classIdPoint.x);
        rows.push_back(row);
    }

    cv::Mat prototypeMatrix;             // K x (maskH*maskW)
    if (maskCount > 0)
        prototypeMatrix = cv::Mat(maskCount, prototypes.size[2] * prototypes.size[3],
                                  CV_32F, prototypes.ptr<float>());
    const YoloLetterbox geometry{params_.inputWidth, params_.inputHeight, scale,
                                 padX, padY};

    std::vector<int> kept;
    cv::dnn::NMSBoxes(boxes, scores, params_.confidenceThreshold,
                      params_.nmsThreshold, kept, 1.0f, params_.maxObjects);
    std::vector<BlobMetaData> metadata;
    std::vector<cv::Rect> labelAreas;
    for (int index : kept)
    {
        const cv::Rect& box = boxes[index];
        const int classId = classIds[index];
        const std::string label = classId < static_cast<int>(params_.classNames.size())
                                      ? params_.classNames[classId]
                                      : "class" + std::to_string(classId);
        const std::string text = label + " " +
                                 cv::format("%.2f", scores[index]);
        BlobMetaData metadataItem;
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
            const float* coefficients = output.ptr<float>(rows[index]) + classOffset + classCount;
            metadataItem.points = drawYoloMask(prototypeMatrix, prototypes.size[2],
                                               prototypes.size[3], coefficients, box,
                                               geometry, color, result);
        }
        cv::rectangle(result, box, boxColor, maskCount > 0 ? 1 : 2);
        drawDetectionLabel(result, labelAreas, box, text, labelColor);
        metadataItem.id = classId;
        metadataItem.center = {box.x + box.width * 0.5f,
                               box.y + box.height * 0.5f};
        metadataItem.area = scores[index];
        metadataItem.confidence = scores[index];
        metadataItem.boundingBox = box;
        metadata.push_back(metadataItem);
    }
    return {result, metadata};
}
