#include "platform/hw_jpeg.hpp"

#ifdef MTV3_BOARD

#include <rockchip/mpp_buffer.h>
#include <rockchip/mpp_frame.h>
#include <rockchip/mpp_meta.h>
#include <rockchip/mpp_packet.h>
#include <rockchip/rk_mpi.h>
#include <rockchip/rk_venc_cfg.h>
#include <rga/im2d.h>
#include <rga/rga.h>

#include <algorithm>
#include <iostream>

namespace
{
constexpr int kMaxFailures = 5;

int alignUp(int value, int step) { return (value + step - 1) / step * step; }
}

struct HwJpegEncoder::Impl
{
    MppCtx ctx = nullptr;
    MppApi* mpi = nullptr;
    MppBufferGroup group = nullptr;
    MppBuffer frameBuffer = nullptr;
    MppBuffer packetBuffer = nullptr;
    int width = 0;
    int height = 0;
    int horStride = 0;
    int verStride = 0;
    int quality = 0;
    int failures = 0;
    bool disabled = false;

    void close()
    {
        if (ctx)
        {
            mpi->reset(ctx);
            mpp_destroy(ctx);
        }
        if (frameBuffer)
            mpp_buffer_put(frameBuffer);
        if (packetBuffer)
            mpp_buffer_put(packetBuffer);
        if (group)
            mpp_buffer_group_put(group);
        ctx = nullptr;
        mpi = nullptr;
        group = nullptr;
        frameBuffer = nullptr;
        packetBuffer = nullptr;
        width = height = 0;
    }

    bool open(int w, int h, int q)
    {
        close();
        horStride = alignUp(w, 16);
        verStride = alignUp(h, 16);
        const size_t frameSize =
            static_cast<size_t>(alignUp(horStride, 64)) * alignUp(verStride, 64) * 3 / 2;

        if (mpp_buffer_group_get_internal(&group, MPP_BUFFER_TYPE_DRM) != MPP_OK ||
            mpp_buffer_get(group, &frameBuffer, frameSize) != MPP_OK ||
            mpp_buffer_get(group, &packetBuffer, frameSize) != MPP_OK)
            return false;
        if (mpp_create(&ctx, &mpi) != MPP_OK)
            return false;
        MppPollType timeout = MPP_POLL_BLOCK;
        if (mpi->control(ctx, MPP_SET_OUTPUT_TIMEOUT, &timeout) != MPP_OK ||
            mpp_init(ctx, MPP_CTX_ENC, MPP_VIDEO_CodingMJPEG) != MPP_OK)
            return false;

        MppEncCfg cfg = nullptr;
        if (mpp_enc_cfg_init(&cfg) != MPP_OK)
            return false;
        mpp_enc_cfg_set_s32(cfg, "prep:width", w);
        mpp_enc_cfg_set_s32(cfg, "prep:height", h);
        mpp_enc_cfg_set_s32(cfg, "prep:hor_stride", horStride);
        mpp_enc_cfg_set_s32(cfg, "prep:ver_stride", verStride);
        mpp_enc_cfg_set_s32(cfg, "prep:format", MPP_FMT_YUV420SP);
        mpp_enc_cfg_set_s32(cfg, "rc:mode", MPP_ENC_RC_MODE_FIXQP);
        mpp_enc_cfg_set_s32(cfg, "rc:fps_in_flex", 0);
        mpp_enc_cfg_set_s32(cfg, "rc:fps_in_num", 30);
        mpp_enc_cfg_set_s32(cfg, "rc:fps_in_denorm", 1);
        mpp_enc_cfg_set_s32(cfg, "rc:fps_out_flex", 0);
        mpp_enc_cfg_set_s32(cfg, "rc:fps_out_num", 30);
        mpp_enc_cfg_set_s32(cfg, "rc:fps_out_denorm", 1);
        mpp_enc_cfg_set_s32(cfg, "rc:gop", 1);
        mpp_enc_cfg_set_s32(cfg, "codec:type", MPP_VIDEO_CodingMJPEG);
        mpp_enc_cfg_set_s32(cfg, "jpeg:q_factor", q);
        mpp_enc_cfg_set_s32(cfg, "jpeg:qf_max", 99);
        mpp_enc_cfg_set_s32(cfg, "jpeg:qf_min", 1);
        const MPP_RET configured = mpi->control(ctx, MPP_ENC_SET_CFG, cfg);
        mpp_enc_cfg_deinit(cfg);
        if (configured != MPP_OK)
            return false;

        width = w;
        height = h;
        quality = q;
        return true;
    }

    // BGR любого размера -> NV12 width x height в frameBuffer, одним проходом RGA.
    bool scale(const cv::Mat& bgr)
    {
        rga_buffer_t src = wrapbuffer_virtualaddr_t(
            bgr.data, bgr.cols, bgr.rows, static_cast<int>(bgr.step / 3), bgr.rows,
            RK_FORMAT_BGR_888);
        rga_buffer_t dst = wrapbuffer_fd_t(
            mpp_buffer_get_fd(frameBuffer), width, height, horStride, verStride,
            RK_FORMAT_YCbCr_420_SP);
        const IM_STATUS status = imresize_t(src, dst, 0, 0, INTER_LINEAR, 1);
        return status == IM_STATUS_SUCCESS || status == IM_STATUS_NOERROR;
    }

    bool compress(std::string& jpeg)
    {
        MppFrame frame = nullptr;
        if (mpp_frame_init(&frame) != MPP_OK)
            return false;
        mpp_frame_set_width(frame, width);
        mpp_frame_set_height(frame, height);
        mpp_frame_set_hor_stride(frame, horStride);
        mpp_frame_set_ver_stride(frame, verStride);
        mpp_frame_set_fmt(frame, MPP_FMT_YUV420SP);
        mpp_frame_set_eos(frame, 0);
        mpp_frame_set_buffer(frame, frameBuffer);

        // Выходной буфер тоже должен быть dma-buf: задаём его сами.
        MppPacket packet = nullptr;
        mpp_packet_init_with_buffer(&packet, packetBuffer);
        mpp_packet_set_length(packet, 0);
        mpp_meta_set_packet(mpp_frame_get_meta(frame), KEY_OUTPUT_PACKET, packet);

        const MPP_RET put = mpi->encode_put_frame(ctx, frame);
        mpp_frame_deinit(&frame);
        if (put != MPP_OK)
        {
            mpp_packet_deinit(&packet);
            return false;
        }

        MppPacket encoded = nullptr;
        if (mpi->encode_get_packet(ctx, &encoded) != MPP_OK || !encoded)
            return false;
        const char* data = static_cast<const char*>(mpp_packet_get_pos(encoded));
        const size_t length = mpp_packet_get_length(encoded);
        const bool ok = data && length > 0;
        if (ok)
            jpeg.assign(data, length);
        mpp_packet_deinit(&encoded);
        return ok;
    }
};

HwJpegEncoder::HwJpegEncoder() : impl_(new Impl) {}

HwJpegEncoder::~HwJpegEncoder()
{
    impl_->close();
    delete impl_;
}

bool HwJpegEncoder::encode(const cv::Mat& bgr, int maxWidth, int quality, std::string& jpeg)
{
    Impl& s = *impl_;
    if (s.disabled || bgr.empty() || bgr.type() != CV_8UC3 || !bgr.isContinuous())
        return false;

    // Размеры выхода чётные (NV12); ширина не больше maxWidth.
    const double ratio = bgr.cols > maxWidth ? static_cast<double>(maxWidth) / bgr.cols : 1.0;
    const int width = std::max(16, cvRound(bgr.cols * ratio) & ~1);
    const int height = std::max(16, cvRound(bgr.rows * ratio) & ~1);
    quality = std::max(1, std::min(quality, 99));

    bool ok = true;
    if (!s.ctx || s.width != width || s.height != height || s.quality != quality)
        ok = s.open(width, height, quality);
    ok = ok && s.scale(bgr) && s.compress(jpeg);
    if (ok)
    {
        s.failures = 0;
        return true;
    }

    s.close();
    if (++s.failures >= kMaxFailures)
    {
        s.disabled = true;
        std::cerr << "hardware JPEG disabled after " << kMaxFailures
                  << " failures, using software encoder" << std::endl;
    }
    return false;
}

#else  // !MTV3_BOARD

struct HwJpegEncoder::Impl {};

HwJpegEncoder::HwJpegEncoder() : impl_(nullptr) {}
HwJpegEncoder::~HwJpegEncoder() = default;

bool HwJpegEncoder::encode(const cv::Mat&, int, int, std::string&)
{
    return false;
}

#endif
