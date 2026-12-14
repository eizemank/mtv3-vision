#pragma once

#include <memory>
#include "model/yolo_params.hpp"
#include "processing/i_frame_processor.hpp"

std::unique_ptr<IFrameProcessor> makeRknnSsdProcessor(const YoloParams& params);
