#pragma once

#include <opencv2/core.hpp>
#include <rga/im2d.h>
#include <rga/rga.h>
#include <cstdio>

// Synchronous virtual-address jobs. The caller retains both Mats until completion.
class RgaBgr
{
public:
    bool convert(const cv::Mat& src, cv::Mat& dst, cv::Size size)
    {
        const bool nv12 = src.type() == CV_8UC1;
        const int height = nv12 ? src.rows * 2 / 3 : src.rows;
        if (failures_ >= 3 || (!nv12 && src.type() != CV_8UC3) ||
            src.step % src.elemSize() || src.empty() || size.empty())
            return false;
        dst.create(size, CV_8UC3);
        auto input = wrapbuffer_virtualaddr_t(src.data, src.cols, height,
            static_cast<int>(src.step / src.elemSize()), height,
            nv12 ? RK_FORMAT_YCbCr_420_SP : RK_FORMAT_BGR_888);
        auto output = wrapbuffer_virtualaddr_t(dst.data, dst.cols, dst.rows,
            static_cast<int>(dst.step / 3), dst.rows, RK_FORMAT_BGR_888);
        const auto status = imresize_t(input, output, 0, 0, INTER_LINEAR, 1);
        const bool ok = status == IM_STATUS_SUCCESS || status == IM_STATUS_NOERROR;
        if (!reported_ || ok != lastOk_)
            std::fprintf(stderr, "RGA %s %dx%d -> BGR %dx%d %s (status %d)\n",
                nv12 ? "NV12" : "BGR", src.cols, height, dst.cols, dst.rows,
                ok ? "active" : "using OpenCV", int(status));
        reported_ = true;
        lastOk_ = ok;
        failures_ = ok ? 0 : failures_ + 1;
        return ok;
    }

private:
    int failures_ = 0;
    bool reported_ = false, lastOk_ = false;
};
