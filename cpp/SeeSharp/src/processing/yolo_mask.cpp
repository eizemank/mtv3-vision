#include "processing/yolo_mask.hpp"

#include <algorithm>

#include <opencv2/imgproc.hpp>

namespace
{
const cv::Scalar kMaskColors[] = {
    {246, 92, 139}, {22, 115, 249}, {129, 185, 16}, {68, 68, 239},
    {246, 130, 59}, {8, 179, 234}, {153, 72, 236}, {166, 184, 20}};
constexpr size_t kMaskColorCount = sizeof(kMaskColors) / sizeof(kMaskColors[0]);
constexpr size_t kMaxContourPoints = 64;
} // namespace

cv::Scalar yoloMaskColor(int classId)
{
    return kMaskColors[static_cast<size_t>(std::max(0, classId)) % kMaskColorCount];
}

// Считается только область рамки: логиты прототипов обрезаются по рамке,
// растягиваются до её размера в кадре и сравниваются с нулём (sigmoid(0)=0.5).
std::vector<cv::Point2f> drawYoloMask(const cv::Mat& prototypes, int maskHeight,
                                      int maskWidth, const float* coefficients,
                                      const cv::Rect& box, const YoloLetterbox& letterbox,
                                      const cv::Scalar& color, cv::Mat& result)
{
    const cv::Mat weights(1, prototypes.rows, CV_32F, const_cast<float*>(coefficients));
    const cv::Mat logits = cv::Mat(weights * prototypes).reshape(1, maskHeight);

    // рамка кадра -> letterbox -> сетка прототипов
    const float scale = letterbox.scale;
    const float toMaskX = static_cast<float>(maskWidth) / letterbox.inputWidth;
    const float toMaskY = static_cast<float>(maskHeight) / letterbox.inputHeight;
    const int left = cvFloor((box.x * scale + letterbox.padX) * toMaskX);
    const int top = cvFloor((box.y * scale + letterbox.padY) * toMaskY);
    const int right = cvCeil(((box.x + box.width) * scale + letterbox.padX) * toMaskX);
    const int bottom = cvCeil(((box.y + box.height) * scale + letterbox.padY) * toMaskY);
    const cv::Rect area = cv::Rect(left, top, right - left, bottom - top) &
                          cv::Rect(0, 0, maskWidth, maskHeight);
    if (area.empty())
        return {};

    // Обрезок сетки покрывает рамку с запасом до ячейки: растягиваем его в
    // координаты кадра и берём из результата ровно рамку.
    const float frameLeft = (area.x / toMaskX - letterbox.padX) / scale;
    const float frameTop = (area.y / toMaskY - letterbox.padY) / scale;
    const float cellWidth = 1.0f / (toMaskX * scale);
    const float cellHeight = 1.0f / (toMaskY * scale);
    cv::Mat stretched;
    cv::resize(logits(area), stretched,
               cv::Size(std::max(1, cvRound(area.width * cellWidth)),
                        std::max(1, cvRound(area.height * cellHeight))),
               0, 0, cv::INTER_LINEAR);
    const cv::Rect inside = cv::Rect(box.x - cvRound(frameLeft), box.y - cvRound(frameTop),
                                     box.width, box.height) &
                            cv::Rect(0, 0, stretched.cols, stretched.rows);
    if (inside.empty())
        return {};
    const cv::Mat mask = stretched(inside) > 0.0f;
    const cv::Rect target = cv::Rect(box.x, box.y, inside.width, inside.height) &
                            cv::Rect(0, 0, result.cols, result.rows);
    if (target.size() != inside.size())
        return {};

    cv::Mat region = result(target);
    cv::Mat tinted(region.size(), region.type(), color);
    cv::addWeighted(region, 0.55, tinted, 0.45, 0.0, tinted);
    tinted.copyTo(region, mask);

    std::vector<std::vector<cv::Point>> contours;
    cv::findContours(mask.clone(), contours, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);
    if (contours.empty())
        return {};
    const auto largest = std::max_element(
        contours.begin(), contours.end(),
        [](const std::vector<cv::Point>& a, const std::vector<cv::Point>& b) {
            return cv::contourArea(a) < cv::contourArea(b);
        });
    std::vector<cv::Point> outline;
    double epsilon = std::max(0.5, 0.004 * cv::arcLength(*largest, true));
    do
    {
        cv::approxPolyDP(*largest, outline, epsilon, true);
        epsilon *= 1.5;
    } while (outline.size() > kMaxContourPoints);

    std::vector<cv::Point2f> points;
    for (cv::Point& point : outline)
    {
        point += target.tl();
        points.emplace_back(static_cast<float>(point.x), static_cast<float>(point.y));
    }
    cv::polylines(result, outline, true, color, 2);
    return points;
}
