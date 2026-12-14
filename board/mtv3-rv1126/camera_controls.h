#pragma once
#include <stdint.h>
#include <stdio.h>
#include <math.h>

/* Same-board ABI. mainCV atomically replaces both records on Apply/Save.
 * The RAM file survives a daemon restart but never a reboot. */
#define MTV3_CONTROL_PATH "/dev/shm/mtv3-camera-controls"
#define MTV3_CONTROL_VERSION 0x4d334301u
struct mtv3_sensor {
    int32_t awb, red, green, blue; /* ISP Q8, unity = 256 */
    int32_t ae, target, exposure_us, gain, digital_pct;
};
struct mtv3_controls {
    uint32_t version;
    struct mtv3_sensor camera[2];
};

static inline int mtv3_valid_sensor(const struct mtv3_sensor *s)
{
    return (s->awb == 0 || s->awb == 1) && (s->ae == 0 || s->ae == 1) &&
        s->red >= 128 && s->red <= 1023 && s->blue >= 128 && s->blue <= 1023 &&
        s->green >= 128 && s->green <= 1023 && s->target >= 20 && s->target <= 220 &&
        s->exposure_us >= 100 && s->exposure_us <= 33000 &&
        s->gain >= 16 && s->gain <= 248 && s->digital_pct >= 100 && s->digital_pct <= 500;
}

static inline int mtv3_read_sensor(const char *path, int index, struct mtv3_sensor *out)
{
    struct mtv3_controls packet;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    int ok = fread(&packet, sizeof packet, 1, f) == 1 && fgetc(f) == EOF;
    fclose(f);
    if (!ok || packet.version != MTV3_CONTROL_VERSION || index < 0 || index > 1 ||
        !mtv3_valid_sensor(&packet.camera[index])) return 0;
    *out = packet.camera[index];
    return 1;
}

static inline int mtv3_exposure_lines(int us, double line_us, int low, int high)
{
    int lines = (int)lround(us / line_us);
    return lines < low ? low : lines > high ? high : lines;
}
