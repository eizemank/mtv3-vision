#pragma once
#include "../../../../board/mtv3-rv1126/camera_controls.h"
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <unistd.h>

namespace mtv3 {
using nlohmann::json;

inline mtv3_sensor sensorSettings(const json& camera)
{
    auto j = camera.value("sensor", json::object());
    auto mode = [&](const char* key) {
        auto value = j.value(key, "auto");
        if (value != "manual" && value != "auto")
            throw std::invalid_argument(std::string(key) + " must be auto or manual");
        return value == "auto";
    };
    auto integer = [&](const char* key, int fallback) {
        if (!j.contains(key)) return fallback;
        const auto& v = j.at(key);
        if (!v.is_number_integer() || v < 0 || v > 33000)
            throw std::invalid_argument(std::string(key) + " must be a valid integer");
        return v.get<int>();
    };
    mtv3_sensor sensor{mode("awb"), integer("red", 256), integer("green", 256),
        integer("blue", 256), mode("exposure"), integer("target", 110),
        integer("exposure_us", 10000), integer("gain", 64), integer("digital_pct", 100)};
    if (!mtv3_valid_sensor(&sensor))
        throw std::invalid_argument("Camera sensor setting outside the supported range");
    return sensor;
}

// Stage first so an invalid detector configuration cannot publish new lens settings.
class PendingControls {
    char tmp_[sizeof(MTV3_CONTROL_PATH ".XXXXXX")] = MTV3_CONTROL_PATH ".XXXXXX";
public:
    explicit PendingControls(const json& general)
    {
        mtv3_controls packet{MTV3_CONTROL_VERSION,
            {sensorSettings(general), sensorSettings(general.value("camera1", json::object()))}};
        int fd = mkstemp(tmp_);
        if (fd < 0) throw std::runtime_error("Cannot stage MTV3 camera controls");
        auto n = write(fd, &packet, sizeof packet);
        if (close(fd) || n != sizeof packet) {
            unlink(tmp_);
            throw std::runtime_error("Cannot write MTV3 camera controls");
        }
    }
    PendingControls(const PendingControls&) = delete;
    PendingControls& operator=(const PendingControls&) = delete;
    ~PendingControls() { if (tmp_[0]) unlink(tmp_); }
    void publish()
    {
        if (rename(tmp_, MTV3_CONTROL_PATH))
            throw std::runtime_error("Cannot publish MTV3 camera controls");
        tmp_[0] = 0;
    }
};
}
