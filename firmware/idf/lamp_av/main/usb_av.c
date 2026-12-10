/*
 * CAM12 USB Host 胶水层：引脚探测 → 汇总三路配置 → 启动 → 插拔事件分发。
 *
 * 为什么单独一个模块：usb_stream 全局只有一份状态机，uvc_streaming_config /
 * uac_streaming_config / usb_streaming_start 必须恰好各调一次。让咪头/喇叭/
 * 摄像头各自 start 会互相踩（第二个 config 直接 ESP_ERR_INVALID_STATE）。
 *
 * 引脚探测（docs/40 P0 的判据）：GPIO19=D-、GPIO20=D+，输入下拉读电平。
 *   0/0 = CAM12 没上电/没接/没共地（当前硬件状态）；
 *   0/1 = D+ 上拉，全速设备在位，正常；
 *   1/0 = D+/D- 接反。
 * 探测完 gpio_reset_pin 释放，USB PHY 接管这两脚。探测不阻塞启动：
 * 设备晚点插上也没关系，驱动支持热插拔，CONNECTED 事件会补打日志。
 *
 * 串口命令（UART0，就是看日志的口）：beep = 喇叭提示音（半双工），
 * stat = 三路状态。没有 WiFi 也能验证 M5/M6。
 */
#include <stdio.h>
#include <string.h>

#include "audio_impl.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "uac_spk.h"
#include "usb_av.h"
#include "usb_stream.h"
#include "uvc_cam.h"

static const char *TAG = "usb_av";

#define PIN_USB_DM GPIO_NUM_19
#define PIN_USB_DP GPIO_NUM_20

static volatile bool s_connected;

bool usb_av_connected(void)
{
    return s_connected;
}

static void pin_probe(void)
{
    /* ① 内部下拉采样：设备没接/没上电时 D-/D+ 都应为 0；
     *   全速设备在位时 D+ 会被设备的 1.5 kΩ 上拉到 1。这是 docs/40 P0 的原始判据。 */
    const gpio_config_t in_pd = {
        .pin_bit_mask = (1ULL << PIN_USB_DM) | (1ULL << PIN_USB_DP),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&in_pd);
    esp_rom_delay_us(500);
    const int dm_pd = gpio_get_level(PIN_USB_DM);
    const int dp_pd = gpio_get_level(PIN_USB_DP);

    /* ② 内部上拉采样：用来区分「悬空/没上电」和「D± 被硬短到 GND」。
     *   上拉后读 1 = 该脚悬空或设备已自带上拉（正常/未上电都可能）；
     *   上拉后仍是 0 = 被短到地（线序错、焊锡搭桥、接到 GND）。 */
    const gpio_config_t in_pu = {
        .pin_bit_mask = (1ULL << PIN_USB_DM) | (1ULL << PIN_USB_DP),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&in_pu);
    esp_rom_delay_us(500);
    const int dm_pu = gpio_get_level(PIN_USB_DM);
    const int dp_pu = gpio_get_level(PIN_USB_DP);

    /* 探测完必须释放：USB PHY 启动后会接管这两脚。 */
    gpio_reset_pin(PIN_USB_DM);
    gpio_reset_pin(PIN_USB_DP);

    ESP_LOGI(TAG, "pin probe D-/D+: pulldown=%d/%d pullup=%d/%d", dm_pd, dp_pd, dm_pu, dp_pu);

    if (dm_pd == 0 && dp_pd == 1) {
        ESP_LOGI(TAG, "-> full-speed device present (D+ pull-up seen), good to go");
    } else if (dm_pd == 0 && dp_pd == 0 && dm_pu == 1 && dp_pu == 1) {
        ESP_LOGW(TAG,
                 "-> lines floating: CAM12 unpowered/unplugged. "
                 "check red->5V green->GND, and DO NOT plug the PC into the USB port");
    } else if (dm_pd == 0 && dp_pd == 0 && (dm_pu == 0 || dp_pu == 0)) {
        ESP_LOGW(TAG, "-> D-/D+ held low even through the ~45k internal pull-up:");
        ESP_LOGW(TAG,
                 "   1) a USB *host* sits on these pins (PC puts 15k pull-downs on D+/D-). "
                 "Unplug the PC from the board's native USB port, keep only COM5");
        ESP_LOGW(TAG,
                 "   2) CAM12 is wired but unpowered: measure red(5V)-green(GND) ~ 5V "
                 "and make sure CAM12 GND is shared with the board");
    } else if (dm_pd == 1 && dp_pd == 0) {
        ESP_LOGW(TAG, "-> D+/D- swapped? try yellow<->GPIO19 / black<->GPIO20 the other way");
    } else {
        ESP_LOGW(TAG, "-> abnormal levels: recheck wiring (yellow->GPIO19 D-, black->GPIO20 D+)");
    }
}

static void state_cb(usb_stream_state_t state, void *arg)
{
    (void)arg;
    s_connected = (state == STREAM_CONNECTED);
    ESP_LOGW(TAG, "CAM12 %s", s_connected ? "CONNECTED" : "DISCONNECTED");
    uac_mic_on_usb_state(s_connected);
    uac_spk_on_usb_state(state);
    uvc_cam_on_usb_state(state);
}

static void console_task(void *arg)
{
    (void)arg;
    char line[64];
    for (;;) {
        if (fgets(line, sizeof(line), stdin) == NULL) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        line[strcspn(line, "\r\n")] = '\0';
        if (strcmp(line, "beep") == 0) {
            const esp_err_t err = uac_spk_test_tone();
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "beep failed: %s", esp_err_to_name(err));
            }
        } else if (strcmp(line, "stat") == 0) {
            ESP_LOGI(TAG, "usb connected=%d", (int)s_connected);
            uac_mic_dump_stats();
            uac_spk_dump_stats();
            uvc_cam_dump_stats();
        } else if (line[0] != '\0') {
            ESP_LOGI(TAG, "cmds: beep | stat");
        }
    }
}

esp_err_t usb_av_start(void)
{
    pin_probe();

    uvc_config_t uvc = {0};
    esp_err_t err = uvc_cam_fill_config(&uvc);
    if (err != ESP_OK) {
        return err;
    }
    uac_config_t uac = {0};
#if CONFIG_LAMP_AUDIO_SRC_UAC
    uac_mic_fill_config(&uac);
#endif
    uac_spk_fill_config(&uac);

    err = uvc_streaming_config(&uvc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uvc config: %s", esp_err_to_name(err));
        return err;
    }
    err = uac_streaming_config(&uac);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uac config: %s", esp_err_to_name(err));
        return err;
    }
    usb_streaming_state_register(state_cb, NULL);
    err = usb_streaming_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usb start: %s (is USB-Serial-JTAG disabled in sdkconfig?)", esp_err_to_name(err));
        return err;
    }

    xTaskCreatePinnedToCore(console_task, "usb_cmd", 4096, NULL, 2, NULL, 0);
    ESP_LOGI(TAG, "usb host up, waiting for CAM12 (hot-plug ok); cmds: beep | stat");
    return ESP_OK;
}