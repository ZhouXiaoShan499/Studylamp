/*
 * CAM12 的 UAC 喇叭（M5）。
 *
 * 播放通路：uac_spk_streaming_write() → 驱动内部环缓冲 → USB 等时输出。
 * 启动即挂起（FLAG_UAC_SPK_SUSPEND_AFTER_START）：不播的时候不占 USB 带宽，
 * 也避免设备一上电就收到垃圾数据出声。
 *
 * 半双工（docs/43 §5.2）：喇叭和咪头共用一个 USB 设备，播放时把咪头
 * CTRL_SUSPEND + audio_in_set_enabled(false)，防止喇叭声被识别成命令
 * （自激）。播完先挂喇叭再恢复咪头，顺序不能反。
 *
 * 提示音只支持 16 bit 设备格式：CAM12 实测就是 16 bit，其他位深诚实报错，
 * 不做静默降质。真正的 TTS 播报等模型分区扩容后再上（docs/43 §7）。
 */
#include <math.h>
#include <stdint.h>

#include "audio_in.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "uac_spk.h"

static const char *TAG = "spk_uac";

#define SPK_BUF_SIZE 16000
#define TONE_MS 300
#define TONE_HZ 1000
#define TONE_AMP 12000
#define TONE_CHUNKS 6 /* 6 x 50 ms */

static volatile bool s_connected;
static volatile uint32_t s_freq;
static volatile uint16_t s_bit;
static volatile uint8_t s_ch;
static uint32_t s_tones;
static uint32_t s_write_errs;

void uac_spk_fill_config(uac_config_t *cfg)
{
    cfg->spk_ch_num = UAC_CH_ANY;
    cfg->spk_bit_resolution = UAC_BITS_ANY;
    cfg->spk_samples_frequence = UAC_FREQUENCY_ANY;
    cfg->spk_buf_size = SPK_BUF_SIZE;
    cfg->flags |= FLAG_UAC_SPK_SUSPEND_AFTER_START;
}

void uac_spk_on_usb_state(usb_stream_state_t state)
{
    s_connected = (state == STREAM_CONNECTED);
    if (!s_connected) {
        s_freq = 0;
        s_bit = 0;
        s_ch = 0;
        return;
    }
    uac_frame_size_t list[8];
    size_t n = 8, cur = 0;
    if (uac_frame_size_list_get(STREAM_UAC_SPK, list, &n, &cur) == ESP_OK && cur < n) {
        s_freq = list[cur].samples_frequence;
        s_bit = list[cur].bit_resolution;
        s_ch = list[cur].ch_num;
        ESP_LOGI(TAG, "device spk: %u ch / %u bit / %u Hz (%u modes)", (unsigned)s_ch, (unsigned)s_bit,
                 (unsigned)s_freq, (unsigned)n);
    } else {
        ESP_LOGW(TAG, "spk frame list unavailable");
    }
}

esp_err_t uac_spk_test_tone(void)
{
    if (!s_connected) {
        ESP_LOGE(TAG, "no CAM12 connected");
        return ESP_ERR_INVALID_STATE;
    }
    const uint32_t freq = s_freq ? s_freq : 16000;
    const uint8_t ch = s_ch ? s_ch : 1;
    if (s_bit != 16) {
        ESP_LOGE(TAG, "test tone needs 16-bit device format, got %u", (unsigned)s_bit);
        return ESP_ERR_NOT_SUPPORTED;
    }

    audio_in_set_enabled(false);
    usb_streaming_control(STREAM_UAC_MIC, CTRL_SUSPEND, NULL);
    esp_err_t err = usb_streaming_control(STREAM_UAC_SPK, CTRL_RESUME, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spk resume: %s", esp_err_to_name(err));
        usb_streaming_control(STREAM_UAC_MIC, CTRL_RESUME, NULL);
        audio_in_set_enabled(true);
        return err;
    }
    usb_streaming_control(STREAM_UAC_SPK, CTRL_UAC_VOLUME, (void *)80);

    const size_t chunk_frames = freq / 20; /* 50 ms */
    const size_t chunk_bytes = chunk_frames * ch * 2;
    int16_t *buf = heap_caps_malloc(chunk_bytes, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        err = ESP_ERR_NO_MEM;
    } else {
        double phase = 0.0;
        const double step = 2.0 * 3.14159265358979 * TONE_HZ / (double)freq;
        for (int c = 0; c < TONE_CHUNKS && err == ESP_OK; ++c) {
            for (size_t i = 0; i < chunk_frames; ++i) {
                const int16_t v = (int16_t)(TONE_AMP * sinf((float)phase));
                phase += step;
                for (uint8_t k = 0; k < ch; ++k) {
                    buf[i * ch + k] = v;
                }
            }
            err = uac_spk_streaming_write(buf, chunk_bytes, 500);
            if (err != ESP_OK) {
                s_write_errs++;
                ESP_LOGE(TAG, "write: %s", esp_err_to_name(err));
            }
        }
        heap_caps_free(buf);
        if (err == ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(100)); /* 等环缓冲里的尾巴播完 */
            s_tones++;
            ESP_LOGI(TAG, "tone done (%u Hz/%u ch, %d ms)", (unsigned)freq, (unsigned)ch, TONE_MS);
        }
    }

    usb_streaming_control(STREAM_UAC_SPK, CTRL_SUSPEND, NULL);
    usb_streaming_control(STREAM_UAC_MIC, CTRL_RESUME, NULL);
    audio_in_set_enabled(true);
    return err;
}

void uac_spk_dump_stats(void)
{
    ESP_LOGI(TAG, "connected=%d fmt=%u Hz/%u bit/%u ch tones=%u write_errs=%u", (int)s_connected,
             (unsigned)s_freq, (unsigned)s_bit, (unsigned)(s_ch ? s_ch : 1), (unsigned)s_tones,
             (unsigned)s_write_errs);
}