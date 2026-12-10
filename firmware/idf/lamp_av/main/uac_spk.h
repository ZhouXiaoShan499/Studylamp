#pragma once

#include "usb_stream.h"

/* UAC 喇叭（M5）。usb_av.c 负责生命周期，这里只管配置与播放。 */
void uac_spk_fill_config(uac_config_t *cfg);
void uac_spk_on_usb_state(usb_stream_state_t state);
/* 300 ms 1 kHz 提示音，播放期间自动做半双工（挂咪头、恢复后再打开）。 */
esp_err_t uac_spk_test_tone(void);
void uac_spk_dump_stats(void);