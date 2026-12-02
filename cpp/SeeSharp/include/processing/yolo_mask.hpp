#pragma once
// Декодирование масок YOLO-seg, общее для OpenCV DNN (YoloProcessor) и
// RKNN (RknnYoloProcessor): маска = sigmoid(коэффициенты · прототипы) > 0.5.

#include <vector>

#include <opencv2/core.hpp>

/// Как кадр вписан во вход сети (letterbox)
struct YoloLetterbox
{
    int inputWidth = 640;
    int inputHeight = 640;
    float scale = 1.0f;                  // пиксель кадра -> пиксель входа сети
    int padX = 0;
    int padY = 0;
};

/// Цвет маски класса (BGR)
cv::Scalar yoloMaskColor(int classId);

/// Рисует маску объекта на result и возвращает её контур в координатах кадра
/// (до 64 точек). prototypes — матрица K x (maskHeight*maskWidth), CV_32F;
/// coefficients — K коэффициентов маски этого объекта; box — рамка в кадре.
std::vector<cv::Point2f> drawYoloMask(const cv::Mat& prototypes, int maskHeight,
                                      int maskWidth, const float* coefficients,
                                      const cv::Rect& box, const YoloLetterbox& letterbox,
                                      const cv::Scalar& color, cv::Mat& result);
