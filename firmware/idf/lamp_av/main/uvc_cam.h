#pragma once

#include "usb_stream.h"

/* UVC 摄像头（M6 采集层）。usb_av.c 负责生命周期，这里只管缓冲与帧。 */
esp_err_t uvc_cam_fill_config(uvc_config_t *cfg);
void uvc_cam_on_usb_state(usb_stream_state_t state);
void uvc_cam_dump_stats(void);
/* 拷走最新一帧 MJPEG，返回字节数；还没收到帧返回 0。给 M3 的 HTTP 用。 */
size_t uvc_cam_snapshot(uint8_t *dst, size_t cap);