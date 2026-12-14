#ifdef MTV3_BOARD
#include "platform/lens_focus.hpp"

#include <algorithm>
#include <cmath>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <opencv2/imgproc.hpp>

namespace
{
using namespace std::chrono_literals;
constexpr int limit = 800; // Board travel tested on MTV3. Keep below full DAC current.
constexpr int coarseStep = 80;
constexpr int fineStep = 16;
}

FocusSettings FocusSettings::parse(const nlohmann::json& j)
{
    if (!j.is_object())
        throw std::invalid_argument("focus must be an object");
    const auto mode = j.value("mode", "manual");
    if (mode != "auto" && mode != "manual")
        throw std::invalid_argument("focus.mode must be manual or auto");
    if (j.contains("position") && !j.at("position").is_number_integer())
        throw std::invalid_argument("focus.position must be an integer");
    const double code = j.value("position", 0.0);
    const double x = j.value("x", .5), y = j.value("y", .5);
    if (!(code >= 0 && code <= limit && x >= 0 && x <= 1 && y >= 0 && y <= 1))
        throw std::invalid_argument("focus position must be 0..800 and x,y must be 0..1");
    if (j.contains("camera") && (!j.at("camera").is_number_integer() ||
        (j.at("camera") != 0 && j.at("camera") != 1)))
        throw std::invalid_argument("focus.camera must be 0 or 1");
    return {mode == "auto", static_cast<int>(code), x, y, j.value("camera", 0)};
}

nlohmann::json FocusSettings::json() const
{
    return {{"mode", automatic ? "auto" : "manual"}, {"position", position},
            {"x", x}, {"y", y}, {"camera", camera}};
}

LensFocus& lensFocus()
{
    static LensFocus controller;
    return controller;
}

LensFocus::~LensFocus()
{
    if (fd_ >= 0)
        close(fd_);
}

void LensFocus::configure(FocusSettings settings, int rotation, bool refocus)
{
    std::lock_guard<std::mutex> guard(mutex_);
    if (settings.camera == 1) rotation = 180;
    if (!refocus && settings.automatic == settings_.automatic &&
        settings.camera == settings_.camera &&
        settings.position == settings_.position && settings.x == settings_.x &&
        settings.y == settings_.y && rotation == rotation_)
        return;
    settings_ = settings;
    waiting_ = false;
    rotation_ = rotation;
    state_ = State::Pending;
    error_.clear();
    next_ = {};
    verify_ = false;
}

nlohmann::json LensFocus::status()
{
    std::lock_guard<std::mutex> guard(mutex_);
    const char* names[] = {"pending", "manual", "scanning", "scanning", "settling",
                           "locked", "low_contrast", "error"};
    return {{"settings", settings_.json()}, {"state", waiting_ ? "unavailable" : verify_ && state_ == State::Manual ?
            "settling" : names[static_cast<int>(state_)]},
            {"position", position_}, {"max", limit}, {"error", error_}};
}

void LensFocus::fail(const char* reason)
{
    error_ = reason;
    if (fd_ >= 0)
        close(fd_);
    fd_ = -1;
    state_ = State::Error;
    position_ = -1;
}

bool LensFocus::connect()
{
    if (fd_ >= 0)
        return true;
    fd_ = open("/dev/i2c-1", O_RDWR | O_CLOEXEC);
    // Linux uses the 7-bit address. Do not force ownership if a kernel VCM driver binds.
    if (fd_ < 0 || ioctl(fd_, I2C_SLAVE, 0x0c) < 0)
    {
        fail("DW9714P I2C bus unavailable or busy");
        return false;
    }
    return readPosition(position_);
}

bool LensFocus::readPosition(int& code)
{
    unsigned char data[2];
    if (read(fd_, data, sizeof data) != sizeof data)
    {
        fail("DW9714P read failed");
        return false;
    }
    code = ((data[0] & 0x3f) << 4) | (data[1] >> 4);
    return true;
}

void LensFocus::move(int code)
{
    // D9..D0 in bits 13:4, Rockchip's default linear slew setting in bits 3:0.
    const unsigned char data[] = {static_cast<unsigned char>(code >> 4),
                                  static_cast<unsigned char>((code << 4) | 0x0d)};
    if (write(fd_, data, sizeof data) != sizeof data)
    {
        fail("DW9714P write failed");
        return;
    }
    position_ = code;
    verify_ = true;
    samples_ = 0;
    sum_ = 0;
    // Allow time for mechanical settling and queued sensor frames.
    next_ = Clock::now() + 100ms;
}

double LensFocus::sharpness(const cv::Mat& luma) const
{
    // Map the normalized preview point back to the unrotated sensor image.
    double x = settings_.x, y = settings_.y;
    if (rotation_ == 90) { x = settings_.y; y = 1 - settings_.x; }
    if (rotation_ == 180) { x = 1 - settings_.x; y = 1 - settings_.y; }
    if (rotation_ == 270) { x = 1 - settings_.y; y = settings_.x; }
    const int w = std::max(1, luma.cols / 5), h = std::max(1, luma.rows / 5);
    const cv::Rect roi(std::clamp(cvRound(x * luma.cols) - w / 2, 0, luma.cols - w),
                       std::clamp(cvRound(y * luma.rows) - h / 2, 0, luma.rows - h), w, h);
    cv::Mat smooth, dx, dy;
    cv::GaussianBlur(luma(roi), smooth, {3, 3}, 0);
    cv::Sobel(smooth, dx, CV_16S, 1, 0);
    cv::Sobel(smooth, dy, CV_16S, 0, 1);
    const double light = std::max(16., cv::mean(smooth)[0]);
    return (dx.dot(dx) + dy.dot(dy)) / (roi.area() * light * light);
}

bool LensFocus::needsSecondary()
{
    std::lock_guard<std::mutex> guard(mutex_);
    return settings_.automatic && settings_.camera == 1 && state_ != State::Error;
}

void LensFocus::secondaryUnavailable()
{
    std::lock_guard<std::mutex> guard(mutex_);
    if (!settings_.automatic || settings_.camera != 1 || state_ == State::Error) return;
    if (state_ == State::Coarse || state_ == State::Fine)
        move(previous_);
    if (state_ != State::Error) {
        state_ = State::Pending;
        waiting_ = true;
    }
}

void LensFocus::onFrame(const cv::Mat& luma, int camera)
{
    std::lock_guard<std::mutex> guard(mutex_);
    // Manual commands still work if the secondary sensor is offline.
    if (camera != (settings_.automatic ? settings_.camera : 0)) return;
    waiting_ = false;
    const auto now = Clock::now();
    if (state_ == State::Error || now < next_)
        return;
    if (state_ == State::Pending)
    {
        if (!connect())
            return;
        drops_ = 0;
        if (!settings_.automatic)
        {
            state_ = State::Manual;
            if (position_ != settings_.position)
                move(settings_.position);
            return;
        }
        previous_ = std::min(position_, limit);
        bestScore_ = -1;
        minScore_ = INFINITY;
        end_ = limit;
        state_ = State::Coarse;
        move(0);
        return;
    }
    if (verify_)
    {
        int actual;
        if (!readPosition(actual))
            return;
        if (actual != position_)
        {
            fail("DW9714P position readback mismatch");
            return;
        }
        verify_ = false;
    }
    if (state_ == State::Manual)
        return;

    const double score = sharpness(luma);
    if (state_ == State::Locked || state_ == State::LowContrast)
    {
        next_ = now + 400ms;
        if (now < cooldown_)
            return;
        const bool changed = state_ == State::Locked ? score < lockedScore_ * .55 :
                             score > std::max(.003, lockedScore_ * 1.8);
        drops_ = changed ? drops_ + 1 : 0;
        if (drops_ >= 3)
            state_ = State::Pending;
        return;
    }
    sum_ += score;
    if (++samples_ < 2)
        return;
    const double avg = sum_ / samples_;
    if (state_ == State::Settling)
    {
        lockedScore_ = avg;
        cooldown_ = now + 3s;
        state_ = weak_ ? State::LowContrast : State::Locked;
        return;
    }
    minScore_ = std::min(minScore_, avg);
    if (avg > bestScore_)
    {
        bestScore_ = avg;
        best_ = position_;
    }
    const int step = state_ == State::Coarse ? coarseStep : fineStep;
    if (position_ + step <= end_)
    {
        move(position_ + step);
        return;
    }
    if (state_ == State::Coarse)
    {
        end_ = std::min(limit, best_ + coarseStep);
        state_ = State::Fine;
        move(std::max(0, best_ - coarseStep));
        return;
    }
    weak_ = bestScore_ < .003 || bestScore_ < minScore_ * 1.08;
    state_ = State::Settling;
    move(weak_ ? previous_ : best_);
}
#endif
