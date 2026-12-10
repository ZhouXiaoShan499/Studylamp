/*
 * CAM12 的 UAC 咪头作为 audio_in 的实现（M2b，docs/43 §6.3）。
 *
 * 数据通路：USB 回调 → 原始环缓冲 → 转换任务 → 16 kHz 单声道 int16 环缓冲
 *           → uac_mic_read()（voice_pipeline 消费）。
 *
 * 三条硬规矩：
 *   1. mic_cb 里只做 xRingbufferSend（官方注释 cannot block in here!），
 *      格式转换一律放独立任务；
 *   2. 增益 ×1：CAM12 模块自带音量，不能再乘 i2s_mic.c 的 ×8；
 *   3. 设备没连上时 uac_mic_read 返回 0（等满 timeout），voice_pipeline
 *      会喂静音并打 starved 日志 —— 按键和灯不受影响，这是"诚实的静音"。
 *
 * 格式适配：每帧的 bit/频率以 mic_frame_t 自带的为准（cb 里原子更新缓存），
 * 声道数只能从 uac_frame_size_list_get() 拿（帧结构里没有），连接时缓存。
 * 16k 直取；32k 2:1、48k 3:1（先组内平均抗混叠）；8k 线性插值 ×2；
 * 24/32 bit 右移到 16 bit；多声道只取第 0 声道。其他格式打日志丢弃。
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "audio_impl.h"
#include "audio_in.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"
#include "freertos/task.h"

static const char *TAG = "mic_uac";

#define RAW_RB_BYTES (16 * 1024)
#define OUT_RB_BYTES (16 * 1024)
#define MIC_BUF_SIZE 8192 /* uac_config_t.mic_buf_size，单块原始数据上限 */
#define MONO_MAX (MIC_BUF_SIZE / 2) /* 16 bit 单声道时的最大样本数 */
#define OUT_PIECE 512 /* 输出环缓冲单块上限，read 侧余量缓冲按它定 */

static RingbufHandle_t s_raw_rb;
static RingbufHandle_t s_out_rb;
static volatile bool s_connected;

/* cb 写、转换任务读。对齐的 32/16 bit 存储在 Xtensa 上是原子的，
 * 格式在枚举后固定，竞态窗口只在插拔瞬间，可接受。 */
static volatile uint32_t s_freq;
static volatile uint16_t s_bit;
static volatile uint8_t s_ch; /* 0 = 还没从描述符拿到 */

static uint32_t s_cb_drops;
static uint32_t s_conv_drops;
static uint32_t s_bad_format;

static int16_t s_mono[MONO_MAX];
static int16_t s_piece[OUT_PIECE];
static size_t s_piece_n;
static int16_t s_cin[2]; /* 降采样组跨块余量，ratio<=3 最多存 2 个 */
static size_t s_cin_n;
static int16_t s_last8k; /* 8k 插值跨块 continuity */
static bool s_have8k;
static int16_t s_carry[OUT_PIECE]; /* read 侧：环缓冲块比请求大时的余量 */
static size_t s_carry_n;

static void mic_cb(mic_frame_t *f, void *arg)
{
    (void)arg;
    s_freq = f->samples_frequence;
    s_bit = f->bit_resolution;
    if (xRingbufferSend(s_raw_rb, f->data, f->data_bytes, 0) != pdTRUE) {
        s_cb_drops++;
    }
}

void uac_mic_fill_config(uac_config_t *cfg)
{
    cfg->mic_ch_num = UAC_CH_ANY;
    cfg->mic_bit_resolution = UAC_BITS_ANY;
    cfg->mic_samples_frequence = UAC_FREQUENCY_ANY;
    cfg->mic_buf_size = MIC_BUF_SIZE;
    cfg->mic_cb = mic_cb;
    cfg->mic_cb_arg = NULL;
}

static void piece_emit(int16_t v)
{
    s_piece[s_piece_n++] = v;
    if (s_piece_n == OUT_PIECE) {
        if (xRingbufferSend(s_out_rb, s_piece, s_piece_n * 2, pdMS_TO_TICKS(50)) != pdTRUE) {
            s_conv_drops++;
        }
        s_piece_n = 0;
    }
}

static void piece_flush(void)
{
    if (s_piece_n) {
        if (xRingbufferSend(s_out_rb, s_piece, s_piece_n * 2, pdMS_TO_TICKS(50)) != pdTRUE) {
            s_conv_drops++;
        }
        s_piece_n = 0;
    }
}

/* 把 s_mono[0..n) 从 freq 降到 16 kHz，组内平均抗混叠，跨块余量进 s_cin。 */
static void decimate(const int16_t *in, size_t n, unsigned ratio)
{
    size_t i = 0;
    while (s_cin_n && s_cin_n < ratio && i < n) {
        s_cin[s_cin_n++] = in[i++];
    }
    if (s_cin_n == ratio) {
        int32_t sum = 0;
        for (unsigned k = 0; k < ratio; ++k) {
            sum += s_cin[k];
        }
        piece_emit((int16_t)(sum / (int32_t)ratio));
        s_cin_n = 0;
    }
    while (i + ratio <= n) {
        int32_t sum = 0;
        for (unsigned k = 0; k < ratio; ++k) {
            sum += in[i + k];
        }
        piece_emit((int16_t)(sum / (int32_t)ratio));
        i += ratio;
    }
    while (i < n) {
        s_cin[s_cin_n++] = in[i++];
    }
}

static void convert_chunk(const uint8_t *raw, size_t bytes)
{
    const uint32_t freq = s_freq;
    const uint16_t bit = s_bit;
    const uint8_t ch = s_ch ? s_ch : 1;
    if (freq == 0 || bit == 0) {
        return; /* 描述符还没就绪，丢 */
    }
    const unsigned ratio = freq / 16000;
    const bool interp8k = (freq == 8000);
    if (!(freq == 16000 || ((ratio == 2 || ratio == 3) && freq % 16000 == 0)) && !interp8k) {
        if (s_bad_format++ == 0) {
            ESP_LOGE(TAG, "unsupported mic format %u Hz / %u bit / %u ch, dropping", (unsigned)freq,
                     (unsigned)bit, (unsigned)ch);
        }
        return;
    }
    if (bit != 16 && bit != 24 && bit != 32) {
        if (s_bad_format++ == 0) {
            ESP_LOGE(TAG, "unsupported bit depth %u", (unsigned)bit);
        }
        return;
    }

    const size_t frame_bytes = (bit / 8) * ch;
    const size_t nframes = bytes / frame_bytes;
    if (nframes == 0 || nframes > MONO_MAX) {
        return;
    }
    for (size_t i = 0; i < nframes; ++i) {
        const uint8_t *p = raw + i * frame_bytes; /* 只取第 0 声道 */
        int32_t v;
        if (bit == 16) {
            v = (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
        } else if (bit == 24) {
            int32_t t = (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16));
            if (t & 0x800000) {
                t |= (int32_t)0xFF000000;
            }
            v = t >> 8;
        } else {
            int32_t t = (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
                                  ((uint32_t)p[3] << 24));
            v = t >> 16;
        }
        s_mono[i] = (int16_t)v;
    }

    if (interp8k) {
        for (size_t i = 0; i < nframes; ++i) {
            if (s_have8k) {
                piece_emit((int16_t)(((int32_t)s_last8k + s_mono[i]) / 2));
            }
            piece_emit(s_mono[i]);
            s_last8k = s_mono[i];
            s_have8k = true;
        }
    } else if (ratio == 1) {
        for (size_t i = 0; i < nframes; ++i) {
            piece_emit(s_mono[i]);
        }
    } else {
        decimate(s_mono, nframes, ratio);
    }
    piece_flush();
}

static void conv_task(void *arg)
{
    (void)arg;
    for (;;) {
        size_t sz = 0;
        uint8_t *raw = xRingbufferReceive(s_raw_rb, &sz, pdMS_TO_TICKS(100));
        if (raw == NULL) {
            continue;
        }
        convert_chunk(raw, sz);
        vRingbufferReturnItem(s_raw_rb, raw);
    }
}

esp_err_t uac_mic_start(void)
{
    if (s_raw_rb != NULL) {
        return ESP_OK;
    }
    s_raw_rb = xRingbufferCreateWithCaps(RAW_RB_BYTES, RINGBUF_TYPE_BYTEBUF, MALLOC_CAP_SPIRAM);
    s_out_rb = xRingbufferCreateWithCaps(OUT_RB_BYTES, RINGBUF_TYPE_BYTEBUF, MALLOC_CAP_SPIRAM);
    if (s_raw_rb == NULL || s_out_rb == NULL) {
        ESP_LOGE(TAG, "ringbuf alloc failed (PSRAM)");
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreatePinnedToCore(conv_task, "uac_conv", 4096, NULL, 5, NULL, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "plumbing ready @ %d Hz mono int16, gain=x1 (waiting for CAM12)", AUDIO_IN_RATE);
    return ESP_OK;
}

void uac_mic_on_usb_state(bool connected)
{
    s_connected = connected;
    s_cin_n = 0;
    s_have8k = false;
    if (!connected) {
        s_freq = 0;
        s_bit = 0;
        s_ch = 0;
        return;
    }
    uac_frame_size_t list[8];
    size_t n = 8, cur = 0;
    if (uac_frame_size_list_get(STREAM_UAC_MIC, list, &n, &cur) == ESP_OK && cur < n) {
        s_ch = list[cur].ch_num;
        ESP_LOGI(TAG, "device mic: %u ch / %u bit / %u Hz (%u modes)", (unsigned)list[cur].ch_num,
                 (unsigned)list[cur].bit_resolution, (unsigned)list[cur].samples_frequence, (unsigned)n);
    } else {
        ESP_LOGW(TAG, "mic frame list unavailable, assume mono");
    }
}

size_t uac_mic_read(int16_t *pcm, size_t samples, uint32_t timeout_ms)
{
    if (pcm == NULL || samples == 0 || s_out_rb == NULL) {
        return 0;
    }
    if (!s_connected) {
        /* 没设备时等满 timeout 再返回 0：保持和 I2S starved 一样的节奏，
         * 否则 voice_pipeline 会空转喂静音。 */
        if (timeout_ms) {
            vTaskDelay(pdMS_TO_TICKS(timeout_ms));
        }
        return 0;
    }

    size_t done = 0;
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    while (done < samples) {
        if (s_carry_n) {
            const size_t take = (samples - done < s_carry_n) ? samples - done : s_carry_n;
            memcpy(pcm + done, s_carry, take * 2);
            done += take;
            s_carry_n -= take;
            if (s_carry_n) {
                memmove(s_carry, s_carry + take, s_carry_n * 2);
            }
            continue;
        }
        TickType_t wait = 0;
        if (timeout_ms) {
            const TickType_t now = xTaskGetTickCount();
            if (now >= deadline) {
                break;
            }
            wait = deadline - now;
        }
        size_t sz = 0;
        int16_t *item = xRingbufferReceive(s_out_rb, &sz, wait);
        if (item == NULL) {
            break;
        }
        const size_t n = sz / 2;
        const size_t take = (samples - done < n) ? samples - done : n;
        memcpy(pcm + done, item, take * 2);
        done += take;
        if (n > take) {
            memcpy(s_carry, item + take, (n - take) * 2);
            s_carry_n = n - take;
        }
        vRingbufferReturnItem(s_out_rb, item);
    }
    return done;
}

void uac_mic_dump_stats(void)
{
    ESP_LOGI(TAG, "connected=%d fmt=%u Hz/%u bit/%u ch cb_drops=%u conv_drops=%u bad_fmt=%u",
             (int)s_connected, (unsigned)s_freq, (unsigned)s_bit, (unsigned)(s_ch ? s_ch : 1),
             (unsigned)s_cb_drops, (unsigned)s_conv_drops, (unsigned)s_bad_format);
}