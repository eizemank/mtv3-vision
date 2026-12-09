#pragma once
// CameraSource — IFrameSource поверх cv::VideoCapture (аналог camera_source.py).
// Только десктоп: на модуле videoio не собирается, источник — ShmSource.

#include <atomic>

#include <opencv2/opencv.hpp>

// Сервисные сборки (модуль CM5, хост с веб-интерфейсом) не должны завершаться,
// когда камера перестала отдавать кадры: источник переоткрывается.
#if defined(RASPBERRY_CM5) || defined(HOST_WEB_UI)
#define SEESHARP_CAMERA_REOPEN 1
#include <chrono>
#include <iostream>
#include <thread>
#endif

#include "pipeline/i_frame_source.hpp"

// Бэкенд захвата хост-камеры: V4L2 на Linux, DirectShow на Windows
#ifdef _WIN32
constexpr int kDefaultCameraBackend = cv::CAP_DSHOW;
#else
constexpr int kDefaultCameraBackend = cv::CAP_V4L2;
#endif

class CameraSource : public IFrameSource
{
public:
    explicit CameraSource(int device = 0, int backend = kDefaultCameraBackend,
                          int width = 0, int height = 0, int requestedFps = 0,
                          bool useMjpeg = false)
        : device_(device), backend_(backend), width_(width), height_(height),
          requestedFps_(requestedFps), useMjpeg_(useMjpeg), cap_(device, backend)
    {
        if (cap_.isOpened())
            configure();
    }

    bool read(cv::Mat& frame) override
    {
#ifdef SEESHARP_CAMERA_REOPEN
        // Пока камера молчит, веб-интерфейс и транспорты продолжают работать:
        // блок видео показывает «нет кадров», а захват повторяется раз в секунду.
        for (unsigned attempt = 0; !released_; ++attempt)
        {
            if (cap_.isOpened() && cap_.read(frame) && !frame.empty())
                return true;
            if (attempt % 30 == 0)
            {
                std::cerr << "Camera " << device_ << " stopped delivering frames; "
                             "reopening every second" << std::endl;
            }
            // Несжатое видео часто не помещается в полосу USB (usbip, хаб), и
            // камера замолкает. Камера без MJPEG запрос формата проигнорирует.
            if (!useMjpeg_)
            {
                useMjpeg_ = true;
                std::cerr << "  capture without MJPEG delivers no frames: uncompressed "
                             "video often exceeds the USB (usbip/hub) bandwidth; "
                             "retrying with MJPEG" << std::endl;
            }
            cap_.release();
            std::this_thread::sleep_for(std::chrono::seconds(1));
            if (released_)
                break;
            if (cap_.open(device_, backend_))
                configure();
        }
        return false;
#else
        return cap_.read(frame);
#endif
    }
    bool isOpened() const override { return cap_.isOpened(); }
    void release() override
    {
        released_ = true;
        cap_.release();
    }

    double fps() const
    {
        double f = cap_.get(cv::CAP_PROP_FPS);
        return f > 0 ? f : 25.0;
    }

private:
    void configure()
    {
        if (useMjpeg_)
            cap_.set(cv::CAP_PROP_FOURCC,
                     cv::VideoWriter::fourcc('M', 'J', 'P', 'G'));
        if (width_ > 0)
            cap_.set(cv::CAP_PROP_FRAME_WIDTH, width_);
        if (height_ > 0)
            cap_.set(cv::CAP_PROP_FRAME_HEIGHT, height_);
        if (requestedFps_ > 0)
            cap_.set(cv::CAP_PROP_FPS, requestedFps_);
        cap_.set(cv::CAP_PROP_BUFFERSIZE, 1);
    }

    int device_;
    int backend_;
    int width_;
    int height_;
    int requestedFps_;
    bool useMjpeg_;
    std::atomic<bool> released_{false};
    cv::VideoCapture cap_;
};
