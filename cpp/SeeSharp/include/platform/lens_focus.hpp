#pragma once

#include <chrono>
#include <mutex>
#include <string>
#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>

struct FocusSettings
{
    bool automatic = false;
    int position = 0;
    double x = .5, y = .5;
    int camera = 0;

    static FocusSettings parse(const nlohmann::json& j);
    nlohmann::json json() const;
};

// Only the selected camera drives the shared actuator. Web requests enqueue
// changes without waiting for the lens or recreating a detector.
class LensFocus
{
public:
    ~LensFocus();
    void configure(FocusSettings settings, int rotation, bool refocus = false);
    void onFrame(const cv::Mat& luma, int camera = 0);
    bool needsSecondary();
    void secondaryUnavailable();
    nlohmann::json status();

private:
    using Clock = std::chrono::steady_clock;
    enum class State { Pending, Manual, Coarse, Fine, Settling, Locked, LowContrast, Error };
    std::mutex mutex_;
    FocusSettings settings_;
    int rotation_ = 0, fd_ = -1;
    State state_ = State::Pending;
    int position_ = -1, previous_ = 0, best_ = 0, end_ = 0, samples_ = 0, drops_ = 0;
    double sum_ = 0, bestScore_ = 0, minScore_ = 0, lockedScore_ = 0;
    Clock::time_point next_{}, cooldown_{};
    std::string error_;
    bool verify_ = false, weak_ = false;
    bool waiting_ = false;

    bool connect();
    bool readPosition(int& code);
    void fail(const char* reason);
    void move(int code);
    double sharpness(const cv::Mat& luma) const;
};

LensFocus& lensFocus();
