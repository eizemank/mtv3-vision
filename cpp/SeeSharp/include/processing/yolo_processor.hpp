#pragma once

#include <string>
#include <vector>

#include <opencv2/dnn.hpp>

#include "model/yolo_params.hpp"
#include "processing/i_frame_processor.hpp"

/// YOLOv8/11 через OpenCV DNN: детекция (один выход) и сегментация (YOLO-seg,
/// второй выход — прототипы масок; контур объекта уходит в BlobMetaData::points)
class YoloProcessor : public IFrameProcessor
{
public:
    explicit YoloProcessor(const YoloParams& params);
    std::pair<cv::Mat, std::vector<BlobMetaData>> process(cv::Mat& frame) override;

private:
    YoloParams params_;
    cv::dnn::Net net_;
    std::vector<std::string> outputNames_;
};
