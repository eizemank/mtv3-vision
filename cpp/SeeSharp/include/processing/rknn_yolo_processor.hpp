#pragma once

#include <cstdint>
#include <vector>

#include "model/yolo_params.hpp"
#include "processing/i_frame_processor.hpp"

/// YOLO на NPU RV1126. Детекция — один выход; сегментация (YOLO-seg,
/// object_detection.mask_coefficients > 0) — второй выход с прототипами масок.
class RknnYoloProcessor : public IFrameProcessor
{
public:
    explicit RknnYoloProcessor(const YoloParams& params);
    ~RknnYoloProcessor() override;

    std::pair<cv::Mat, std::vector<BlobMetaData>> process(cv::Mat& frame) override;

private:
    bool loadModel();
    /// false — ошибка NPU; prototypes заполняется только у модели сегментации
    bool infer(const cv::Mat& rgb, std::vector<float>& predictions,
               std::vector<float>& prototypes);

    YoloParams params_;
    uint64_t context_ = 0;
    uint32_t outputCount_ = 1;
    uint32_t predictionOutput_ = 0;      // индекс выхода с предсказаниями
    uint32_t prototypeOutput_ = 0;       // индекс выхода с прототипами масок
    bool prototypesChannelsLast_ = false;
    int maskHeight_ = 0;
    int maskWidth_ = 0;
};
