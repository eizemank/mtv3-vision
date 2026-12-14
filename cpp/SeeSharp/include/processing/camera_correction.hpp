#pragma once

#include "model/general_params.hpp"
#include <cmath>
#include <opencv2/imgproc.hpp>

// Immutable after configuration. Frame processing shares the small lookup
// table across threads and skips all work for neutral camera settings.
class CameraCorrection
{
public:
    CameraCorrection() = default;

    explicit CameraCorrection(const GeneralParams& p)
    {
        const auto& preset = p.colorPreset;
        monochrome_ = preset == "grayscale" || preset == "sepia";
        sepia_ = preset == "sepia";
        cv::Vec3d gain(p.whiteBalanceBlue, p.whiteBalanceGreen, p.whiteBalanceRed);
        if (preset == "warm")
            gain = gain.mul(cv::Vec3d(.82, 1, 1.16));
        if (preset == "cool")
            gain = gain.mul(cv::Vec3d(1.16, 1, .82));
        gain *= std::exp2(p.exposureEv) * p.contrast;
        const bool negative = preset == "negative";
        if (!negative && gain == cv::Vec3d(1, 1, 1) && p.brightness == 0)
            return;

        lut_.create(1, 256, CV_8UC3);
        for (int i = 0; i < 256; ++i)
            for (int c = 0; c < 3; ++c)
                lut_.at<cv::Vec3b>(0, i)[c] = cv::saturate_cast<uchar>(
                    (negative ? 255 - i : i) * gain[c] + p.brightness);
    }

    void apply(cv::Mat& frame) const
    {
        if (!lut_.empty())
            cv::LUT(frame, lut_, frame);
        if (monochrome_)
        {
            cv::Mat gray;
            cv::cvtColor(frame, gray, cv::COLOR_BGR2GRAY);
            if (sepia_)
                cv::transform(gray, frame, cv::Matx<float, 3, 1>(.78f, 1.f, 1.18f));
            else
                cv::cvtColor(gray, frame, cv::COLOR_GRAY2BGR);
        }
    }

private:
    cv::Mat lut_;
    bool monochrome_ = false;
    bool sepia_ = false;
};
