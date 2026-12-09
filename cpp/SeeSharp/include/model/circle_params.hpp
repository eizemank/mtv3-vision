#pragma once

#include <opencv2/core.hpp>

struct CircleParams
{
    double minRadius;
    double maxRadius;
    double houghParam1;
    double houghParam2;
    int distance; // TODO (DD): Need to think about it - what is actually means
    cv::Scalar drawColor{0, 255, 0};  // BGR, цвет окружностей на кадре результата
};