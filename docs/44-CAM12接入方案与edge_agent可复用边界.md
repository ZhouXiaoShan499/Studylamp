# 44 CAM12 接入方案与 edge_agent 可复用边界

> **文档性质**：执行方案（可直接照着接线 / 烧录 / 验证）。
>
> **关联**：[38 摄像头语音一体化](38-摄像头语音一体化改造方案.md)、[41 迁移评估](41-Arduino固件迁移IDF与CAM12语音控制方案.md)、[42 固定 IDF](42-固定ESP-IDF实施方案.md)、[43 可执行方案](43-全量迁移与CAM12咪头开关灯可执行方案.md)。
>
> **一句话**：CAM12 是 **USB 设备**（UVC 摄像头 + UAC 咪头 + UAC 喇叭），
> 接它的代码 **不在 edge_agent**，而在本仓库的 `firmware/idf/lamp_av`；
> 现在**固件已齐，只差硬件枚举**（`D-/D+=0/0`）。

---

## 0. 结论先行

| 问题 | 结论 |
|---|---|
| 能参考 `application/edge_agent` 的代码来接 CAM12 吗 | **不能**。edge_agent 是 ESP-IDF 的云端 AI Agent（WiFi 配网 / HTTP 控制台 / LLM / IM / FATFS），`components/` 只有 `app_config`、`cmd_wifi`、`http_server`，**没有摄像头、没有 USB Host、没有 UVC/UAC** |
| 那 CAM12 的代码在哪 | 已经在 **`firmware/idf/lamp_av`**：`usb_av.c`（总开关）+ `uvc_cam.c`（摄像头）+ `uac_mic.c`（咪头）+ `uac_spk.c`（喇叭），底层是 vendored 的 `usb_stream` 1.4.0 |
| 现在差什么 | **只差硬件枚举**：开机日志 `pin probe ... pulldown=0/0`，说明 CAM12 没上电 / 没接 / 没共地 / D± 接反 |
| 最优动作 | 按 §2 接线 → 让日志出现 `pulldown=0/1` + `full-speed device present` → `CAM12 CONNECTED` |
| edge_agent 真的一点用没有吗 | 有，但只对 **M3/M4（WiFi 配网 + 网页控制台 + 云 LLM）** 有结构参考价值，**和摄像头无关**（见 §5） |

> 关键认知：**"接 CAM12" 不是一次代码迁移，而是一次硬件接线 + 枚举验证。**
> 把 edge_agent 的代码搬进 lamp，只会得到一套 WiFi / LLM / 网页，仍然点不亮 CAM12。

---

## 1. 两个工程到底各是什么

| 维度 | `esp-claw/application/edge_agent` | `lamp/firmware/idf/lamp_av` |
|---|---|---|
| 定位 | 云端 AI Agent 固件 | 桌面机器人（LAMP-1）主固件 |
| 框架 | ESP-IDF 5.5.x | ESP-IDF 5.4.3 |
| 组件 | `app_config` / `cmd_wifi` / `http_server` | `usb_stream`（vendored）+ esp-sr |
| 联网 | WiFi STA+AP、网页配置、mDNS | ⛔ 尚未做（M3） |
| 大模型 | OpenAI / Claude / 百炼 / IM Bot | 云端 ASR/LLM 代码在 Arduino `cloud_asr.cpp`，IDF 侧待 M4 |
| 摄像头 | ❌ 无 | ✅ `uvc_cam.c`（UVC，PSRAM 双槽快照） |
| 麦克风 | ❌ 无 | ✅ `uac_mic.c`（UAC）+ `i2s_mic.c`（INMP441 备用） |
| 喇叭 | ❌ 无 | ✅ `uac_spk.c`（UAC 提示音，半双工） |
| 文件系统 | 双 FAT 分区 | LittleFS/单分区；分区表 `factory 3M + model 6M` |
| 结论 | **做"云 + 网页"的参考** | **做"CAM12 硬件"的唯一工程** |

---

## 2. CAM12 硬件接线（面包板 / 台架）

CAM12 走 **USB 2.0 全速**，ESP32-S3 用 **USB Host** 模式接它。接线固定为：

| CAM12 线 | 接到 ESP32-S3 | 说明 |
|---|---|---|
| 红（VBUS/5V） | **5V**（板载 5V 排针） | 必须 5V，不要接 3V3 |
| 绿（GND） | **GND** | 必须与主控**共地**，这是 `0/0` 最常见原因 |
| 黄（D−） | **GPIO19** | USB D− |
| 黑（D+） | **GPIO20** | USB D+ |
| 烧录/日志 | **UART Type-C → COM5** | GPIO19/20 已让给摄像头，日志只能走 UART0 |

> ⚠️ 三条硬规则：
> 1. **不要**把电脑 USB 插到板子的 USB 口（会和摄像头抢 D+/D−）；
> 2. 摄像头电流较大，**建议外部 5V 供电并与板子共地**；
> 3. 若 D+/D− 标反，表现是 `pulldown=1/0`，把黄黑对调即可（固件会提示 `swapped`）。

---

## 3. 枚举判读（开机那一行怎么读）

本次把 `usb_av.c` 的 `pin_probe()` 升级成 **下拉 + 上拉两次采样**，
开机日志形如：

```text
I usb_av: pin probe D-/D+: pulldown=0/1 pullup=1/1
I usb_av: -> full-speed device present (D+ pull-up seen), good to go
```

四个数字 = 内部**下拉**时读到的 `D-/D+` + 内部**上拉**时读到的 `D-/D+`。对照表：

| pulldown | pullup | 判定 | 下一步 |
|---|---|---|---|
| `0/1` | 任意 | ✅ 全速设备在位 | 等 `CAM12 CONNECTED` |
| `0/0` | `1/1` | ⚠️ 线路悬空：**没上电 / 没接 / 没共地** | 量 5V、GND 通断、共地 |
| `0/0` | 含 `0` | ⚠️ **被外部强下拉拽住**（PC 主机 15 kΩ 下拉 / 摄像头没上电） | 拔掉 PC 的 USB、量 5 V、确认共地 |
| `1/0` | 任意 | ⚠️ **D+/D− 接反** | 黄黑对调 |
| 其它 | — | 异常 | 按提示重查线序 |

判读顺序建议：**先看下拉是否 0/1 → 不是再看上拉 1/1 还是含 0 → 最后才怀疑 D± 反**。
这样能一步定位是"没电"还是"短路"还是"接反"，不用反复烧录试。

---

## 4. 固件现状（`firmware/idf/lamp_av/main`）

| 文件 | 作用 | 与 CAM12 的关系 |
|---|---|---|
| `usb_av.c` | 引脚探测 → 汇总三路配置 → 一次 `usb_streaming_start` → 插拔分发 | **总开关**；本次升级了 `pin_probe()` |
| `uvc_cam.c` | UVC 收帧（5×55 KB PSRAM）+ 统计 + 最新帧快照 | 摄像头图像 |
| `uac_mic.c` | UAC 咪头 → 16 kHz/单声道/int16（16k 直取 / 32k 2:1 / 48k 3:1） | 语音输入 |
| `uac_spk.c` | UAC 喇叭：`beep` 提示音，播放期半双工挂咪头 | 语音输出 |
| `audio_in.c/.h` | 音频源抽象（UAC / I2S 二选一，默认 UAC） | 语音输入的收敛层 |
| `voice_pipeline.c` | esp-sr AFE + MultiNet7，5 条命令 → `lamp_state` | 说话开/关灯 |
| `sdkconfig.defaults` | 关 USB-Serial-JTAG（补丁④）、开 PSRAM/MultiNet7 | 让 USB Host 能装 HCD |

串口命令（UART0/COM5）：`beep` 放提示音、`stat` 打三路状态（frames/fmt/drops）。

> 底层 `components/usb_stream` 是 **1.4.0 + docs/42 §3 的补丁**（`USB_PORT_NUM=0`、
> `peripheral_map`、删 `fifo_bias`）**vendored 进仓库**，离线可编，不依赖 `D:\esp-iot-solution`。

---

## 5. 从 edge_agent 能借鉴什么（只限 M3/M4，不含摄像头）

如果后续目的是"让 CAM12 的画面进网页 / 用云大模型对话"，edge_agent 可以当结构参考，
但**照抄的是网页与配置的组织方式，不是摄像头驱动**：

| 需求 | edge_agent 参考位置 | 说明 |
|---|---|---|
| WiFi STA+AP 配网 | `main/Kconfig.projbuild`（SSID/AP 前缀/重试）、`components/cmd_wifi` | lamp_av 用 `esp_wifi`+`esp_netif` 重写，NVS key 可沿用 Arduino 的 `lampwifi` |
| HTTP / Web 控制台 | `components/http_server/*`（core / config / status / files 分层） | lamp_av 的 `/api/state`、`/api/cmd`、`/api/wifi/*` 可对齐同样分层 |
| 配置持久化 | `components/app_config/app_config.c` | NVS 组织方式可参考；lamp 已有 `lamp_state`/NVS |
| LLM 供应商抽象 | `app_config` 的 provider 字段 + `http_server_config_api.c` | lamp 侧已有腾讯/百炼逻辑（Arduino `cloud_asr.cpp`），IDF 侧 M4 重写 |
| 双 FAT 分区 | `fatfs_image/system` + `storage` | **不建议现在引入**：lamp_av 分区表要留 6 MB `model`，改了会挤爆 |
| 摄像头 / USB / UVC / UAC | ❌ 不存在 | **不要在这里找**，用 lamp_av 自带的 |

**一句话**：edge_agent = "云 + 网页"的样板，lamp_av = "CAM12 硬件"的实现。
两者组合的正确方式是 **M3 把网页/配网思路借过来，接到 lamp_av 的 `uvc_cam_snapshot()`**，
而不是把 edge_agent 整个搬过来。

---

## 6. 执行步骤（照做即可）

```powershell
# 1) 接线：红→5V、绿→GND、黄→GPIO19、黑→GPIO20；日志/烧录走 COM5
# 2) 编译（必须用本工程 idf.bat，钉死 IDF 5.4.3）
cd firmware\idf\lamp_av
.\idf.bat build

# 3) 烧录（只走 COM5，USB 口留给摄像头）
.\idf.bat -p COM5 flash

# 4) 看日志（不要用 idf.py monitor，本机会因 GBK 崩）
D:\Espressif\python_env\idf5.4_py3.11_env\Scripts\python.exe -m serial.tools.miniterm COM5 115200
```

日志期望（从上到下）：

```text
I usb_av: pin probe D-/D+: pulldown=0/1 pullup=1/1
I usb_av: -> full-speed device present (D+ pull-up seen), good to go
W usb_av: CAM12 CONNECTED
...（UVC 分辨率列表 + UAC MIC/SPK 参数）
```

然后逐项验证：

| # | 操作 | 期望 |
|---|---|---|
| 1 | 串口发 `stat` | `usb connected=1`，`cam_uvc: frames=...` 递增 |
| 2 | 串口发 `beep` | 喇叭响 300 ms，日志 `tone done` + `capture suspended` |
| 3 | 对咪头说话 | 每 2 s 一行 `mic peak=... rms=... src=uac` 明显变大 |
| 4 | 说「开灯 / 关灯」 | `MN id=1 prob=...`，灯跟着变（目标 ≥ 6/10） |

> 若日志停在 `pulldown=0/0` + `lines floating`：**不是固件问题**，回到 §2 查 5V/GND/共地。
> `starved=60/60` = USB 没连上；`starved=0/60 + peak=0` 才轮到查咪头。
> 电平日志每 60 帧一行，**第一行约 60 s 才出现**，抓日志别只抓 20 s。

---

## 7. 验收清单（聚焦 CAM12）

| # | 项 | 目标 |
|---|---|---|
| 1 | 枚举 | `pulldown=0/1` + `CAM12 CONNECTED` |
| 2 | 摄像头 | `frames` 递增，`stat` 有 `last=WxH` |
| 3 | 咪头 | `peak` 随说话变化 |
| 4 | 喇叭 | `beep` 可听清，播完不自触发 |
| 5 | 语音开灯 | 「开灯/关灯」≥ 6/10 |
| 6 | 热插拔 | 拔掉再插，`CONNECTED` 自动恢复，不用重启 |

---

## 8. 风险与回退

| 风险 | 处理 |
|---|---|
| 一直是 `0/0` | 换 USB 线 / 外部 5V 供电 / 确认共地；仍不行换一块 CAM12 或 2MP Full-Speed UVC 摄像头 |
| 只有 High-Speed / 3.0V 设备 | S3 只支持全速（FS, 12 Mbps），换 FS 设备 |
| UVC + UAC 并发掉帧 | 降分辨率 / MJPEG / 限帧（`uvc_cam.c` 已用 55 KB 缓冲 + 15 fps） |
| 回声自触发 | 已做半双工（`uac_spk.c` 播放期挂咪头）；AEC 放最后 |
| 搬 edge_agent 导致分区挤爆 | 不要引入双 FAT；`model` 6 MB 不能动 |

**回退**：任何步骤失败 → 重烧 Arduino `lamp_s3_tencent`（全功能对照镜像），
CAM12 相关改动只在 `feat/lamp-av` 分支，不影响演示。

---

## 9. 本次改动清单

| 文件 | 改动 |
|---|---|
| `firmware/idf/lamp_av/main/usb_av.c` | `pin_probe()` 增加内部上拉采样 + 四类明确判定（在位/悬空/短地/接反）；新增 `#include "esp_rom_sys.h"` |
| `firmware/idf/lamp_av/README.md` | 验证清单第 5 条同步为新日志格式与判读 |
| `docs/44-CAM12接入方案与edge_agent可复用边界.md` | 本文 |

> 说明：本次**只改诊断日志，不改 USB 业务逻辑**（`uvc/uac` 三路配置与 `usb_streaming_start` 流程未动），
> 不影响已通过的 M1/M2。

---

## 10. 实测记录（2026-11-30，真机）

测试硬件：ESP32-S3（QFN56 rev v0.2 / 8 MB PSRAM，MAC `d0:cf:13:01:2d:dc`），
烧录/日志走 COM5（CH343 UART），摄像头数据口为 GPIO19/20。

### 10.1 编译（`idf.bat build`）

```
[15/25] Building C object esp-idf/main/CMakeFiles/__idf_main.dir/usb_av.c.obj
[23/25] Linking CXX executable lamp_av.elf
Generated .../build/lamp_av.bin
lamp_av.bin binary size 0xffc90 bytes. Smallest app partition is 0x300000 bytes. 0x200370 bytes (67%) free.
```
→ **零警告、零错误**，app 分区余量 67 %。

### 10.2 烧录（`idf.bat -p COM5 flash` / `app-flash`）

```
Chip is ESP32-S3 (QFN56) (revision v0.2)
Features: WiFi, BLE, Embedded PSRAM 8MB (AP_3v3)
Wrote 1048000 bytes (555671 compressed) at 0x00010000 in 12.5 seconds
Hash of data verified.
Hard resetting via RTS pin...
```
→ 引导、分区表、app、srmodels 全部校验通过。

### 10.3 上电日志（关键行）

```
I (779) app_init: Project name:     lamp_av
I (919) state: boot 60% @ 4300K (study)
W (919) state: boot 60% @ 4300K (study)
I (920) gpio: GPIO[19]| ... Pullup: 0| Pulldown: 1     <- ① 内部下拉
I (937) gpio: GPIO[20]| ... Pullup: 0| Pulldown: 1
I (945) gpio: GPIO[19]| ... Pullup: 1| Pulldown: 0     <- ② 内部上拉
I (953) gpio: GPIO[20]| ... Pullup: 1| Pulldown: 0
I (982) usb_av: pin probe D-/D+: pulldown=0/0 pullup=0/0
W (987) usb_av: -> D-/D+ held low even through the ~45k internal pull-up:
W (993) usb_av:    1) a USB *host* sits on these pins (PC puts 15k pull-downs on D+/D-)...
W (1006) usb_av:    2) CAM12 is wired but unpowered: measure red(5V)-green(GND) ~ 5V...
I (997) USB_STREAM: UVC Streaming Config Succeed, Version: 1.4.0
I (1008) USB_STREAM: UAC Streaming Config Succeed, Version: 1.4.0
I (1055) USB_STREAM: USB Streaming Start Succeed
I (1055) usb_av: usb host up, waiting for CAM12 (hot-plug ok); cmds: beep | stat
I (1084) MODEL_LOADER: Successfully load srmodels
I (1092) voice: MultiNet model: mn7_cn
I (2154) voice: add [1] da kai deng ... [5] zui liang -> ESP_OK
W (2258) voice: ready: say 'da kai deng' / 'guan deng' / ...
```

### 10.4 串口命令验证

```
>>> stat
I (8179) usb_av: usb connected=0
I (8179) mic_uac: connected=0 fmt=0 Hz/0 bit/1 ch ...
I (8179) spk_uac: connected=0 fmt=0 Hz/0 bit/1 ch tones=0 ...
I (8184) cam_uvc: frames=0 last=0x0 0 B oversize=0 snap=0 B

>>> beep
E (15170) spk_uac: no CAM12 connected
W (15170) usb_av: beep failed: ESP_ERR_INVALID_STATE
```
→ 命令通路、半双工保护、诚实计数全部正确；`connected=0` 时拒绝发提示音是预期行为。

### 10.5 结论（这次测试真正回答的问题）

| 项 | 结果 |
|---|---|
| 固件能否编过 / 烧进去 / 跑起来 | ✅ 全部通过（编译 0 warning、flash hash verified、boot 正常） |
| 灯 / 按键 / 离线命令词 | ✅ 上电 60 % @ 4300 K，MultiNet7 5 条命令加载成功 |
| USB Host + UVC/UAC 三路配置 | ✅ `UVC/UAC Streaming Config Succeed` + `USB Streaming Start Succeed` |
| 串口 `stat` / `beep` | ✅ 响应正确，未连接时给出 `no CAM12 connected` |
| **CAM12 为什么还不出图** | ❌ **D-/D+ 被外部强下拉拽住**：`pullup=0/0`（45 kΩ 内部上拉都拉不起来） |

`pullup=0/0` 的物理含义：这两根线对地阻抗远低于 45 kΩ。两种最常见来源：

1. **PC 主机挂在这两根线上**——USB 主机在 D+/D− 上有 15 kΩ 下拉，且 D+/D− 对称；
   对应操作：把板子原生 USB 口那根线从电脑上拔掉，只保留 COM5（CH343）用于烧录/日志。
2. **CAM12 接了线但没上电**——未上电的摄像头芯片 ESD 钳位会把两根线一起拉低；
   对应操作：万用表量 红-绿 ≈ 5 V，确认摄像头 GND 与板子共地。

> 区别于 `pulldown=0/1`：那是**已枚举**（设备 D+ 上有 1.5 kΩ 上拉）。
> 只要看到 `0/1` + `full-speed device present`，`CAM12 CONNECTED` 就会在下一行出现。