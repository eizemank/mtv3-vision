// Native Linux test. Use a private file, never the active daemon control path.
#include "platform/camera_controls.hpp"
#include <cassert>

int main()
{
    using mtv3::sensorSettings;
    using nlohmann::json;
    auto defaults = sensorSettings(json::object());
    assert(defaults.awb && defaults.ae && defaults.target == 110);
    auto first = sensorSettings({{"sensor", {{"awb","manual"},{"blue",680},{"red",279}}}});
    auto second = sensorSettings({{"sensor", {{"exposure","manual"},{"exposure_us",16000},
                                           {"gain",192},{"digital_pct",175}}}});
    mtv3_controls packet{MTV3_CONTROL_VERSION, {first, second}};
    char name[] = "/tmp/mtv3-test-XXXXXX";
    int fd = mkstemp(name);
    assert(fd >= 0);
    assert(write(fd, &packet, sizeof packet) == sizeof packet);
    mtv3_sensor result{};
    assert(mtv3_read_sensor(name, 0, &result));
    assert(!result.awb && result.ae && result.red == 279 && result.blue == 680);
    assert(mtv3_read_sensor(name, 1, &result));
    assert(result.awb && !result.ae && result.gain == 192 && result.digital_pct == 175);
    assert(mtv3_exposure_lines(result.exposure_us, 20., 4, 1650) == 800);
    assert(mtv3_exposure_lines(33000, 19., 4, 1650) == 1650);
    assert(mtv3_exposure_lines(100, 30., 4, 1650) == 4);
    assert(ftruncate(fd, sizeof packet - 1) == 0);
    assert(!mtv3_read_sensor(name, 1, &result) && result.gain == 192);
    close(fd);
    unlink(name);
    for (const json& bad : {json{{"awb","unknown"}}, json{{"red",1024}},
             json{{"gain",15}}, json{{"target",0}}, json{{"exposure_us",1.5}},
             json{{"digital_pct",501}}, json{{"exposure","invalid"}}}) {
        try {
            sensorSettings({{"sensor", bad}});
            assert(false);
        } catch (const std::invalid_argument&) {}
    }
}
