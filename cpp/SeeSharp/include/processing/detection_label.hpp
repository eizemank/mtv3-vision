#pragma once

#include <algorithm>
#include <string>
#include <vector>
#include <opencv2/imgproc.hpp>

inline void drawDetectionLabel(cv::Mat& result, std::vector<cv::Rect>& occupied, const cv::Rect& box,
                               const std::string& text, const cv::Scalar& color)
{
    constexpr double scale = 1.10;
    constexpr int thickness = 2;
    int baseline = 0;
    const auto size = cv::getTextSize(text, cv::FONT_HERSHEY_SIMPLEX, scale, thickness, &baseline);
    // Keep the enlarged class and score visible at the edges of the frame.
    cv::Rect area(0, 0, size.width + 2 * thickness, size.height + baseline + 2 * thickness);
    area.x = std::clamp(box.x, 0, std::max(0, result.cols - area.width));
    const int bottom = std::max(0, result.rows - area.height);
    const int anchor = std::clamp(box.y - area.height, 0, bottom);
    area.y = anchor;
    // Prefer the nearest free line when several boxes share a top edge.
    for (int line = 0; line <= bottom / area.height + 1; ++line)
    {
        const auto freeAt = [&](int y) {
            if (y < 0 || y > bottom) return false;
            area.y = y;
            return std::none_of(occupied.begin(), occupied.end(),
                                [&](const cv::Rect& other) { return !(area & other).area(); });
        };
        if (freeAt(anchor - line * area.height) || freeAt(anchor + line * area.height))
            break;
        area.y = anchor;
    }
    occupied.push_back(area);
    cv::putText(result, text, {area.x + thickness, area.y + size.height + thickness},
                cv::FONT_HERSHEY_SIMPLEX, scale, color, thickness);
}
