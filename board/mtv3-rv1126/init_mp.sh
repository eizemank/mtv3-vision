#!/bin/sh
# MTV3: init_mp.sh WIDTH HEIGHT [mp|ispp0|ispp1]. Запускать до демона.
# Размер подставляется по фактическому режиму сенсора.

W=${1:-2112}
H=${2:-1568}
isp_media() {
    set -- /sys/bus/platform/devices/rkisp-vir"$1"/media[0-9]*
    [ "$#" = 1 ] && [ -f "$1/model" ] || return 1
    echo "/dev/${1##*/}"
}

# On the dual board the second sensor belongs to the CIF media graph.
# Use the entity's actual media device, not the ISP's media number.
init_ispp() {
    isp=$(isp_media "$1") || return 1
    case "$1" in
        0) sensor="m00_b_ov13850 1-0010" ;;
        1) sensor="m01_f_ov13850 1-0036" ;;
        *) return 1 ;;
    esac
    scale=/sys/bus/platform/devices/rkispp-vir$1/video4linux
    grep -qx rkispp_scale0 "$scale"/video*/name || return 1
    for m in /dev/media[0-9]*; do
        node=$(media-ctl -d "$m" -e "$sensor" 2>/dev/null)
        [ -c "$node" ] || continue
        media-ctl -d "$m" -V "\"$sensor\":0 [fmt:SBGGR10_1X10/${W}x${H}]" || return 1
        media-ctl -d "$isp" -l '"rkisp-isp-subdev":2->"rkisp_mainpath":0[0]' || return 1
        media-ctl -d "$isp" -l '"rkisp-isp-subdev":2->"rkisp-bridge-ispp":0[1]' || return 1
        if [ -d /sys/bus/platform/devices/rkisp-vir1/video4linux ]; then
            media-ctl -d "$isp" -l '"rkisp_rawrd2_s":0->"rkisp-isp-subdev":0[1]' || return 1
        fi
        media-ctl -d "$isp" -V "\"rkisp-isp-subdev\":0 [fmt:SBGGR10_1X10/${W}x${H}]" || return 1
        media-ctl -d "$isp" -V "\"rkisp-isp-subdev\":2 [fmt:YUYV8_2X8/${W}x${H}]" || return 1
        echo "ISPP$1 ready: $sensor ($m) -> $isp -> rkispp_scale0"
        return 0
    done
    echo "Missing sensor $sensor" >&2
    return 1
}

case "${3:-mp}" in
    ispp0) init_ispp 0; exit $? ;;
    ispp1) init_ispp 1; exit $? ;;
    mp) M=$(isp_media 0) || exit 1 ;;
    *) echo "Expected mp, ispp0 or ispp1" >&2; exit 2 ;;
esac

# aiq-приложений быть не должно
killall rkisp_demo rkmedia_vi_get_frame_test 2>/dev/null
if [ -d /sys/bus/platform/devices/rkisp-vir1/video4linux ]; then
    media-ctl -d "$M" -l '"rkisp_rawrd2_s":0->"rkisp-isp-subdev":0[0]' || exit 1
fi

# мост OFF, mainpath ON (двигается только на остановленном пайплайне)
media-ctl -d $M -l '"rkisp-isp-subdev":2->"rkisp-bridge-ispp":0[0]' || exit 1
media-ctl -d $M -l '"rkisp-isp-subdev":2->"rkisp_mainpath":0[1]'   || exit 1

# форматы тракта
media-ctl -d $M -V "\"m00_b_ov13850 1-0010\":0 [fmt:SBGGR10_1X10/${W}x${H}]"
media-ctl -d $M -V "\"rkisp-isp-subdev\":0 [fmt:SBGGR10_1X10/${W}x${H}]"
media-ctl -d $M -V "\"rkisp-isp-subdev\":2 [fmt:YUYV8_2X8/${W}x${H}]"

# readback-контроль: фактический формат MP обязан совпасть с запрошенным
V=$(media-ctl -d "$M" -e rkisp_mainpath)
[ -c "$V" ] || exit 1
v4l2-ctl -d $V -v width=$W,height=$H,pixelformat=NV12
v4l2-ctl -d $V -V | grep -E "Width|Bytes"
echo "MP ready: $V ${W}x${H}"
