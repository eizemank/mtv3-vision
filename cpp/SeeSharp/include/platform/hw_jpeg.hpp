#ifndef PLATFORM_HW_JPEG_HPP
#define PLATFORM_HW_JPEG_HPP

#include <opencv2/core.hpp>

#include <string>

// Аппаратное сжатие JPEG на RV1126: RGA уменьшает BGR-кадр и переводит его в
// NV12, VEPU2 (через librockchip_mpp) сжимает. Нужен распределитель dma-buf
// /dev/dri/card0 (CONFIG_DRM в ядре). На остальных платформах класс — заглушка:
// encode() возвращает false, и вызывающий код сжимает программно.
//
// Экземпляр не потокобезопасен: один экземпляр на поток.
class HwJpegEncoder
{
public:
    HwJpegEncoder();
    ~HwJpegEncoder();
    HwJpegEncoder(const HwJpegEncoder&) = delete;
    HwJpegEncoder& operator=(const HwJpegEncoder&) = delete;

    // Кадр шире maxWidth уменьшается с сохранением пропорций. Возвращает false,
    // если аппаратный путь недоступен или кадр сжать не удалось; после нескольких
    // ошибок подряд аппаратный путь отключается до конца работы процесса.
    bool encode(const cv::Mat& bgr, int maxWidth, int quality, std::string& jpeg);

private:
    struct Impl;
    Impl* impl_;
};

#endif
