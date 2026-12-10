/*
 * CAM12 的 UVC 摄像头（M6 采集层）。
 *
 * 只做三件事：给 usb_stream 提供 PSRAM 缓冲、收帧统计、留最新一帧快照。
 * WiFi/HTTP 推流是 M3 的事，这里不碰 —— 快照接口就是给那时用的。
 *
 * 缓冲尺寸沿用官方 usb_camera_mic_spk 例程在 S3 上的验证值：55 KB。
 * 全部放 PSRAM：内部 RAM 要留给 AFE/WiFi，帧缓冲放内部会挤爆。
 * 快照用双槽 + 原子下标翻转：回调写非活跃槽，读侧拷活跃槽，
 * 不加锁（frame_cb 不能阻塞）。极端情况下读到半新半旧帧，M6 可接受。
 */
#include <stdint.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "uvc_cam.h"

static const char *TAG = "cam_uvc";

#define BUF_SIZE (55 * 1024)

static uint8_t *s_xfer_a;
static uint8_t *s_xfer_b;
static uint8_t *s_frame;
static uint8_t *s_snap[2];
static volatile int s_snap_active;
static volatile size_t s_snap_len;

static uint32_t s_frames;
static uint32_t s_oversize;
static uint32_t s_last_w;
static uint32_t s_last_h;
static size_t s_last_bytes;
static int64_t s_last_log_us;

static void frame_cb(uvc_frame_t *f, void *arg)
{
    (void)arg;
    s_frames++;
    s_last_w = f->width;
    s_last_h = f->height;
    s_last_bytes = f->data_bytes;
    if (f->data_bytes <= BUF_SIZE) {
        const int next = 1 - s_snap_active;
        memcpy(s_snap[next], f->data, f->data_bytes);
        s_snap_len = f->data_bytes;
        s_snap_active = next;
    } else {
        s_oversize++;
    }
    if (s_frames % 100 == 0) {
        const int64_t now = esp_timer_get_time();
        const int fps = (int)(100 * 1000000LL / (now - s_last_log_us));
        s_last_log_us = now;
        ESP_LOGI(TAG, "%u frames, %ux%u %u B, ~%d fps", (unsigned)s_frames, (unsigned)s_last_w,
                 (unsigned)s_last_h, (unsigned)s_last_bytes, fps);
    }
}

esp_err_t uvc_cam_fill_config(uvc_config_t *cfg)
{
    s_xfer_a = heap_caps_malloc(BUF_SIZE, MALLOC_CAP_SPIRAM);
    s_xfer_b = heap_caps_malloc(BUF_SIZE, MALLOC_CAP_SPIRAM);
    s_frame = heap_caps_malloc(BUF_SIZE, MALLOC_CAP_SPIRAM);
    s_snap[0] = heap_caps_malloc(BUF_SIZE, MALLOC_CAP_SPIRAM);
    s_snap[1] = heap_caps_malloc(BUF_SIZE, MALLOC_CAP_SPIRAM);
    if (!s_xfer_a || !s_xfer_b || !s_frame || !s_snap[0] || !s_snap[1]) {
        ESP_LOGE(TAG, "PSRAM alloc failed (need 5 x %d B)", BUF_SIZE);
        return ESP_ERR_NO_MEM;
    }
    s_last_log_us = esp_timer_get_time();

    cfg->frame_width = FRAME_RESOLUTION_ANY;
    cfg->frame_height = FRAME_RESOLUTION_ANY;
    cfg->frame_interval = FPS2INTERVAL(15);
    cfg->xfer_buffer_size = BUF_SIZE;
    cfg->xfer_buffer_a = s_xfer_a;
    cfg->xfer_buffer_b = s_xfer_b;
    cfg->frame_buffer_size = BUF_SIZE;
    cfg->frame_buffer = s_frame;
    cfg->frame_cb = frame_cb;
    cfg->frame_cb_arg = NULL;
    return ESP_OK;
}

void uvc_cam_on_usb_state(usb_stream_state_t state)
{
    if (state != STREAM_CONNECTED) {
        return;
    }
    uvc_frame_size_t list[16];
    size_t n = 16, cur = 0;
    if (uvc_frame_size_list_get(list, &n, &cur) != ESP_OK) {
        ESP_LOGW(TAG, "frame list unavailable");
        return;
    }
    for (size_t i = 0; i < n; ++i) {
        ESP_LOGI(TAG, "mode[%u]%s %ux%u interval=%u", (unsigned)i, i == cur ? " *" : "",
                 (unsigned)list[i].width, (unsigned)list[i].height, (unsigned)list[i].interval);
    }
}

size_t uvc_cam_snapshot(uint8_t *dst, size_t cap)
{
    const size_t len = s_snap_len;
    if (len == 0 || dst == NULL || cap == 0) {
        return 0;
    }
    const size_t n = (len < cap) ? len : cap;
    memcpy(dst, s_snap[s_snap_active], n);
    return n;
}

void uvc_cam_dump_stats(void)
{
    ESP_LOGI(TAG, "frames=%u last=%ux%u %u B oversize=%u snap=%u B", (unsigned)s_frames,
             (unsigned)s_last_w, (unsigned)s_last_h, (unsigned)s_last_bytes, (unsigned)s_oversize,
             (unsigned)s_snap_len);
}