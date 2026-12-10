#pragma once

#include <stdbool.h>

#include "esp_err.h"

/*
 * CAM12 USB Host 总开关（docs/43 M2b+M5+M6 的公共底座）。
 * 全局只允许一次 uvc/uac_streaming_config + usb_streaming_start，
 * 三个流（摄像头/咪头/喇叭）的配置在这里汇总，生命周期也归这里。
 */
esp_err_t usb_av_start(void);
bool usb_av_connected(void);