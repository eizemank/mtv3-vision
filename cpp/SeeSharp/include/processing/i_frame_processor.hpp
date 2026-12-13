#pragma once
#include <opencv2/opencv.hpp>
#include <vector>
#include <nlohmann/json.hpp>
#include "model/blob_meta_data.hpp"

class IFrameProcessor
{
public:
    virtual std::pair<cv::Mat, std::vector<BlobMetaData>> process(cv::Mat& frame) = 0; // TODO (DD): = 0 ?
    /// Диагностика последнего кадра для веб-интерфейса (что найдено и почему
    /// объект не собран); null — у детектора её нет. Вызывается из потока HTTP.
    virtual nlohmann::json diagnostics() { return nullptr; }
    virtual ~IFrameProcessor() = default;
};
