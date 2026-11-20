这次硬件方向有一个重要变化：我建议不再沿用之前 ESP32-S3-WROOM-1 + 外接音频电路的设计，而是以 ESP32-S31-Korvo-1 为完整多媒体开发平台，重新组织项目。

原因是它已经集成了我们之前计划增加的大部分硬件：

- 双麦克风阵列
    
- ES8389 音频 Codec
    
- 左右双声道功放
    
- LCD 和触摸接口
    
- MicroSD 卡
    
- 摄像头接口
    
- 16 MB Flash
    
- 16 MB PSRAM
    

这意味着可以省掉第一轮大量外围硬件开发工作，把精力集中在 AI 相册的软件和产品体验上。以上硬件配置来自 Espressif 官方 V1.1 文档。

Espressif+1

## 一、先明确一个关键型号区别

你上传的图片型号是：

[ESP32 解锁实时音视频能力！ESP-WebRTC 正式发布 | 乐鑫科技](https://images.openai.com/static-rsc-4/SzxS4m2oRkPquXcE4RkCf9KaVBB2B40ZT46A2OdyjGVipV2JK0S1maQMu5gXWe54dxvOljNZUnASABsJJ7hRawYZVjbGnpy1Z1UIIC1ZQhgkwb2-vM88_w6L8dKlT1lIf3cTLb5AZ6gG2_8rDt-kxt6rNkwJ0ctq1MbLvDtM0-o?purpose=inline)

[espressif.com](https://www.espressif.com/zh-hans/news/ESP_WebRTC_Release?utm_source=chatgpt.com)

# ESP32-S31-Korvo-1 V1.1

新项目硬件基准

注意：它是 ESP32-S31，不是 ESP32-S3。

这点很重要。之前方案中按照 ESP32-S3 的 GPIO、I2S 和 PSRAM 资源进行的规划，不能直接套用到 S31。

|项目|之前方案|新方案|
|---|---|---|
|主控|ESP32-S3|ESP32-S31|
|模组|WROOM-1|WROOM-3|
|Flash|待确认|16 MB|
|PSRAM|待确认|16 MB|
|LCD|5 英寸方案|4.3 英寸|
|分辨率|800×480 目标|800×480|
|麦克风|需要新增|双模拟麦克风|
|音频 Codec|MAX98357A|ES8389|
|功放|单声道|双声道 3W|
|SD 卡|需要新增|板载|
|摄像头|无|DVP 接口|

LCD 子板采用 16-bit RGB 接口和 GT1151 电容触摸。模组支持 Wi-Fi 6、Bluetooth 5.4 和 Bluetooth Classic。

Espressif+1

我的判断：这块板已经非常接近我们需要的 AI 相册终端主板。
## 二、项目总体设计思路

我建议将项目分成三个独立部分：

1. ESP32-S31 设备端：负责显示、语音、存储、交互。
    
2. AI 云端：负责照片理解、自然语言检索、语音识别和对话。
    
3. 微信小程序：负责照片上传、设备绑定和相册管理。
    

三者通过统一的设备 API 通信。

## 三、重新确定硬件平台能力

先把这块板的资源盘点清楚。

## ESP32-S31-Korvo-1 V1.1 硬件基线

# 16 MB

Flash

# 16 MB

PSRAM

# 800×480

LCD 分辨率

# 4.3"

LCD 尺寸

# 2 × MIC

模拟麦克风

# 2 × 3 W

NS4150B 功放

|外设|已有硬件|
|---|---|
|Audio Codec|ES8389|
|Touch|GT1151|
|MicroSD|4-bit SDIO|
|Camera|DVP，OV3660 / SC101IOT 方案|
|按键|PLAY、SET、VOL-、VOL+|
|RGB LED|WS2812|
|USB|USB-C UART、USB-C 电源、USB-A Host|
|无线|Wi-Fi 6、Bluetooth 5.4、Bluetooth Classic|

规格以官方 ESP32-S31-Korvo-1 V1.1 为准。

Espressif+1

### 这里有三个工程注意事项

1. 音频架构不能按照之前 MAX98357A 的方案编写。

现在采用：

- ES8389：ADC / DAC 音频编解码。
    
- 双模拟麦克风：语音采集。
    
- 双 NS4150B：扬声器功率放大。
    
- I2S TDM：主控与 Codec 之间传输音频。
    
- I2C：Codec 寄存器配置。
    

特别注意，S31-Korvo-1 上 ES8389 的 MCLK 没有连接，官方 BSP 建议采用 16 kHz 音频采样率。需要按照官方音频配置验证采集和播放，不能直接照搬普通 I2S Codec 的配置。

Espressif+1

2. SD 卡和 SPI NAND 不能直接同时使用。

当前开发板默认使用 MicroSD，相关 GPIO 与未焊接的 SPI NAND 电路复用。我们的产品已经需要 MicroSD，所以第一版继续使用 SD 卡，不需要修改 NAND 相关硬件。

Espressif

3. 摄像头暂时不属于必需功能。

虽然板上有摄像头接口，但电子相册不需要一直拍摄。

第一版可以保留摄像头接口，不开发摄像头业务，避免增加图像采集和隐私管理的复杂度。

# 四、软件架构：以官方 BSP 为基础

这是我认为这次项目最重要的开发决策。

不要从零开始写 LCD、触摸、音频和 SD 卡驱动。

Espressif 已经为这块板提供官方 BSP（Board Support Package），并且有针对这块板的照片、音频、显示示例。

官方代码：

- [ESP32-S31-Korvo-1 BSP](https://github.com/espressif/esp-bsp/tree/master/bsp/esp32_s31_korvo_1?utm_source=chatgpt.com)
    
- [Espressif ESP-BSP](https://github.com/espressif/esp-bsp?utm_source=chatgpt.com)
    
- [ESP Codec Device](https://github.com/espressif/esp_codec_dev?utm_source=chatgpt.com)
    
- [ESP LVGL Port](https://github.com/espressif/esp_lvgl_port?utm_source=chatgpt.com)
    

目前官方 BSP 已经支持：

|能力|官方组件|
|---|---|
|LCD|BSP + ESP LCD|
|UI|esp_lvgl_port|
|触摸|esp_lcd_touch_gt1151|
|音频|esp_codec_dev|
|SD 卡|ESP-IDF SDMMC|
|摄像头|esp_video|
|按键|button|
|RGB LED|led_indicator|

ESP-IDF 最低版本要求为 5.4。

GitHub+1

另外，官方已经提供一个非常接近我们需求的示例：

Display, Audio and Photo Example

它能够浏览文件系统中的 JPEG、WAV、TXT 文件，并通过 LVGL 显示照片和播放音频。

这意味着第一阶段可以在官方示例基础上改造，而不是重新造轮子。

GitHub+1

## 4.1 固件架构图

## PhotoFrame Firmware

Application Layer

Photo App · Voice Assistant · Album · Settings

UI Manager

LVGL · 页面 · 动画 · 触摸

Voice Manager

唤醒 · 录音 · 播放 · 会话

Photo Manager

浏览 · JPEG · 缓存 · 收藏

Cloud Manager

HTTPS · WebSocket · 同步

Service Layer

Audio Service · Storage Service · Network Service · Device Service

Official ESP32-S31-Korvo-1 BSP

LCD · GT1151 · ES8389 · SDMMC · Buttons · LED

ESP-IDF / FreeRTOS

这里采用四个业务模块作为核心：

- Photo Manager：管理照片显示和本地缓存。
    
- Voice Manager：管理语音会话。
    
- Cloud Manager：负责云端 API 和照片同步。
    
- UI Manager：管理所有页面和用户交互。
    

底层驱动统一由官方 BSP 负责。

## 4.2 推荐固件工程目录
`ai-photo-frame/`
`│`
`├── main/`
`│   ├── app_main.c`
`│   └── app_config.h`
`│`
`├── components/`
`│   ├── app_ui/`
`│   │   ├── ui_manager.c`
`│   │   ├── ui_home.c`
`│   │   ├── ui_photo.c`
`│   │   ├── ui_voice.c`
`│   │   └── ui_settings.c`
`│   │`
`│   ├── photo_manager/`
`│   │   ├── photo_manager.c`
`│   │   ├── photo_cache.c`
`│   │   └── photo_sync.c`
`│   │`
`│   ├── voice_manager/`
`│   │   ├── voice_manager.c`
`│   │   ├── voice_session.c`
`│   │   └── voice_wakeup.c`
`│   │`
`│   ├── cloud_manager/`
`│   │   ├── cloud_api.c`
`│   │   ├── cloud_ws.c`
`│   │   └── cloud_auth.c`
`│   │`
`│   └── device_manager/`
`│       ├── wifi_manager.c`
`│       └── device_config.c`
`│`
`├── managed_components/`
`│   └── esp32_s31_korvo_1/`
`│`
`├── CMakeLists.txt`
`├── idf_component.yml`
`└── sdkconfig.defaults`
这里的目录是目标结构，不要求一次性创建全部模块。先以官方 BSP 示例验证硬件，再按实际功能增加业务模块。
# 五、云端 AI 系统架构

云端不建议一开始做成复杂的微服务。

采用 FastAPI + PostgreSQL + pgvector + 对象存储即可。

## 5.1 云端模块划分

## AI Photo Cloud

API Gateway / FastAPI

用户认证 · 设备认证 · API 路由

Photo Service

照片上传、删除、相册管理

AI Photo Service

图片描述、OCR、CLIP

Voice Service

STT、LLM、TTS

Device Service

设备状态、同步、命令

基础设施

PostgreSQL

pgvector

S3 Object Storage

Redis（按需）

## 5.2 AI 照片搜索流程

以用户说：

「帮我找一下去年在日本拍摄的樱花照片。」

为例：

1. ESP32 采集语音
    
    双麦克风采集，音频经过 Codec 进入 ESP32。
    
2. 本地唤醒，云端识别
    
    本地检测唤醒词，开始上传语音；云端 STT 得到文本。
    
3. AI Agent 解析意图
    
    提取场景、地点和时间范围。
    
4. 照片检索服务
    
    CLIP 语义检索 + 时间、地点过滤。
    
5. 返回结构化结果
    
    返回 1～5 张匹配照片的 ID、缩略图和元数据。
    
6. 设备显示
    
    从本地 SD 卡读取已有缓存，否则下载缩略图或原图。
    
7. TTS 语音反馈
    
    通过 ES8389 和扬声器播放 AI 回复。
    

## 5.3 照片隐私：混合存储必须有明确规则

这里需要特别说明一个技术限制：

如果照片完全只存在 SD 卡，云端就无法直接使用 CLIP 对原图进行语义检索。

因此建议提供三种照片管理模式：

|模式|原图存储|云端 AI 搜索|
|---|---|---|
|云端相册|云端 + 本地缓存|支持|
|私密本地相册|仅本地|不支持云端搜索|
|选择性 AI 相册|本地为主，授权后上传处理|授权范围内支持|

选择性 AI 相册可以进一步支持只上传低分辨率副本进行云端分析，但这仍然属于照片数据上传，需要用户明确授权。

这样既能保留隐私，又能实现 AI 搜索。

# 六、微信小程序架构

第一版不建议开发独立 iOS / Android App。

微信小程序已经足以完成照片上传和相册管理。

建议设置五个页面：

[Getting the most out of your family album – Famm Help - free printing & easy photo share app for family](https://images.openai.com/static-rsc-4/LUKzVD4bel2pnzXtByN7sl_bTymJvdzpTYBruRBljPKU6QZ4RNCChITU-Flzhv-hJGhUA4HgeakeXxrZlcUxPETBck9F03Fxj4iulVyUUa5NQOp4_wUtf5QESSCTu1tVMUbJeieVPvzaR_bq9n73QbMxoCx9P-9PKMzGa9Cj0qI?purpose=inline)

照片库

照片选择、上传、收藏

[Skylight | Frame Plus](https://images.openai.com/static-rsc-4/ZNRUJC9dUfAG1haoxCMmNow7cmnMSK4g6kt0KTsfnk5vdSreWOgJatSIMPtYjIUQTgoyP9o93xLAIiurKsy_Rc4TQT8AGtRqwx2liGMZM7ficJ_cZ7YUSLJtSpT9dO04A1og5tiLhFvMDe-c_edgX3CcFewqQl753dLAgbuozOw?purpose=inline)

设备管理

设备绑定、在线状态、同步

[Ask Photos to rollout this year as a new way to search your photos in Google Photos with Gemini | TechNave](https://images.openai.com/static-rsc-4/fvbSld2LvJ1ZLzEtR0j5278YklwmOUwcx_Btzz2SR1q1o4_k004mKa11BDlVMbGYS9nvrN4yR9kBdszzGa5CSPNo4eGf9IEYXNY96m4la7dwCMTVmXj-8arcDIfvdGeoFFQqm5FtYgNWT4-bC18jqEd4_elZJwJJO79MMj1b-j8?purpose=inline)

AI 搜索

自然语言找照片

[Acceso a Fotos / Videos y Privacidad – Aura Help Center](https://images.openai.com/static-rsc-4/71DiqGxsBQCQtay69g-h5XPM1PKWFZ-Hg-x_9fHQpDy7C2J-uRQ7RkTdDuELhq-UyLyZApr9wcx6pBDp4AhDJDAg5_S8JsMjS5udTOy7dOKx8ba7VdAxaun9S0SP3U32OdyEYmKcuWDm0AvFYhkKNSlNAGZXRjh7WtKDrJasjVo?purpose=inline)

隐私设置

本地相册、云端授权

建议手机上传照片时使用：

1. 小程序请求上传凭证。
    
2. 服务端生成临时上传地址。
    
3. 小程序直传对象存储。
    
4. 上传完成后通知 FastAPI。
    
5. 服务端创建照片记录。
    
6. 后台执行图片分析。
    
7. 设备通过同步消息获取新照片。
    

避免手机把大文件先传给 ESP32，再由 ESP32 转发云端。这样可以大幅减少设备端内存和网络负担。

# 七、UI 交互设计

4.3 英寸屏幕不适合塞入太多功能。

建议设计为一个以照片为主的界面。

### Home · 相册主页

[PFF-1503W 15,6palcový digitální fotorámeček FULL HD WLAN se](https://images.openai.com/static-rsc-4/OUzfI0Kp0zs7CRKmkXHJwiIDkU6YyS-KPzyXiqZlSySQPEzFRdhNtyXlslgsOMo4Frr8msBvtDUpwr1BDq0KOlstzO0XJCbRAsutqRYzqhffiNZRVlJdK-bd64-LUXZo_8HQ_xApXeGQzg02qAff9aKiW3DQVF9hYc0hjFzP5NQ?purpose=inline)

[kaufland.cz](https://www.kaufland.cz/product/467852760/?utm_source=chatgpt.com)

照片占据主要显示面积，时钟和语音入口尽量轻量。

### Voice · 语音交互

[The Other Me | My voice is my passport - ABC listen](https://images.openai.com/static-rsc-4/7H4YDQaUwlc5lwaYM8RRBv6YR9WHuBa9hyjq645s5wJZ8vo2IQiIXfEa8RvuOxki-DCssGjjcy-qzVXAXA-mzZnckGNDjzG1LtsACfMYaDxZ_Kpwmh9Yvl71nu3-oZKnAA9mlsPMQV68jVYg_h9yjZEgafR6x8v9hM-YS-rJyTA?purpose=inline)

[abc.net.au](https://www.abc.net.au/listen/programs/earshot/earshot-the-other-me-my-voice-is-my-passport/102989466?utm_source=chatgpt.com)

显示聆听状态、识别文本、AI 回复和取消操作。

### Search · 照片搜索

[Nest Hub 3: 3 things we want to see | Android Central](https://images.openai.com/static-rsc-4/rR5Cw70rheRlf152jY6SyOFNjK6jjr6krSLra0SvkiSLoye-fJYJVKn30gIwDqY659EDHQEm3Q_9kyXb2krQBBDy6ngSinpMlpai6yGLC_l1lTayyluTMvwDBO6CGiGfy5z6y5uJ1jETpasa2KiEu-EQghCkl2801ezQHNtZueo?purpose=inline)

[androidcentral.com](https://www.androidcentral.com/accessories/smart-home/nest-hub-3?utm_source=chatgpt.com)

展示搜索条件和多张匹配照片，可触摸切换。

### Settings · 设置

[Features – Hearth Display](https://images.openai.com/static-rsc-4/_Y-slW8GH5htvYQoZ5q1YvG2vWs3SkHmNrTbr6WjweUMaPnyf8Um4u3CHxOnQOhTY2tRMeP9E-BGRC1iskvvdEIkiKj9LPaYFd2D11T2xiL9x5efSzpRpK5FYkXJj5SpKUxKsbmDYsRsKrBXR-8DvV8gSMCtCLQX1rHaM8MaCl0?purpose=inline)

[hearthdisplay.com](https://hearthdisplay.com/pages/features?utm_source=chatgpt.com)

Wi-Fi、亮度、音量、隐私、照片同步和设备信息。

建议 UI 状态机：

```
BOOT
  |
  v
HOME
  |
  +---- VOICE_LISTENING
  |          |
  |          v
  |      PROCESSING
  |          |
  |          +---- PHOTO_SEARCH
  |          |
  |          +---- AI_RESPONSE
  |          |
  |          v
  |         HOME
  |
  +---- PHOTO_BROWSING
  |
  +---- SETTINGS
```

这样不会因为 AI 对话功能加入，就让电子相框失去原本的简洁体验。

# 八、开发实施路线

这次建议采用官方 BSP 驱动优先的开发方式。

不要一开始就开发完整 AI 系统，而是分五个阶段，每个阶段都有可验证的结果。

1. M0：开发板硬件验证
    
    第一优先级
    
    - 安装 ESP32-S31-Korvo-1 官方 BSP。
        
    - 编译运行官方 Factory Demo。
        
    - 验证 LCD 和触摸。
        
    - 验证左右麦克风。
        
    - 验证左右扬声器。
        
    - 验证 SD 卡读写。
        
    - 验证 Wi-Fi。
        
    
    验收：所有现有外设独立正常工作。
    
2. M1：基础电子相册
    
    - LVGL 首页。
        
    - SD 卡照片浏览。
        
    - JPEG 显示。
        
    - 自动轮播。
        
    - 图片缩放和裁剪。
        
    - 本地收藏。
        
    
    验收：不联网也能正常使用电子相册。
    
3. M2：云端照片管理
    
    - FastAPI 服务。
        
    - 微信小程序。
        
    - 照片上传。
        
    - 云端对象存储。
        
    - SD 卡缓存同步。
        
    - 设备绑定。
        
    
    验收：手机上传照片后，电子相册自动显示。
    
4. M3：AI 照片搜索和语音助手
    
    - 双麦克风采集。
        
    - 本地唤醒。
        
    - 云端 STT。
        
    - LLM Agent。
        
    - CLIP 语义检索。
        
    - 云端 TTS。
        
    - 语音搜索照片。
        
    
    验收：用户通过自然语言找到指定照片。
    
5. M4：产品化和 PCB 定制
    
    - 外壳结构设计。
        
    - 声学结构优化。
        
    - 电源和热设计。
        
    - 天线性能验证。
        
    - 定制 PCB。
        
    - EMC 和长时间稳定性测试。
        
    
    验收：形成可量产评估的产品工程样机。
    

# 九、建议重点研究的官方开源代码

这次不需要再到处寻找不确定的第三方项目。Espressif 已经提供了一套非常接近我们需求的开发基础。

[文档 | 乐鑫科技](https://images.openai.com/static-rsc-4/bSuiwG2LzgFx7TYywiqgyBoV7xYCMALsG0VgAq9ARtyZrqEyr-m5_38nZ2PBIk09-EcNK42v-CkOt2zBe8evWbJCBMYjaChTCzgvH5F_3nZwr-jJwydfxusj4KyBjnzuaTTUfXnTacplLUPKkutbsAjbiAnWjsUjckJI6Q7xC9w?purpose=inline)

1. 官方 BSP

必须使用

硬件初始化、LCD、音频、SD 卡、触摸。

[GitHub 源码](https://github.com/espressif/esp-bsp/tree/master/bsp/esp32_s31_korvo_1?utm_source=chatgpt.com)

[15.6" Smart Digital Calendar & Chore Chart, Touchscreen Family Planner | eBay Australia](https://images.openai.com/static-rsc-4/z9a1-AwI4nAYz_YMDjlcjM2xLR9b43RHZH9O_b2qLiTG4jjFTxsuN8W31rKhnq4eh6PXB57ncJkUTdD76Zd7w7vIW8gpTFjP7Qn_dHsZYVNuF1-3D8Cmy0X9G9BiWnJgwf28lboMA7-hUzHTPOOw9s7m1BzeMdjBvwjKKpcTi84?purpose=inline)

2. ESP-BSP Display Audio Photo Example

最适合起步

文件浏览、JPEG、WAV、TXT、LVGL。

[GitHub 源码](https://github.com/espressif/esp-bsp?utm_source=chatgpt.com)

[ESP-Skainet（ESP-SR）のWakeNetについてメモ書き｜えぬでんき](https://images.openai.com/static-rsc-4/o5rnqDHXoedFmr3ORJFEwkc8Np8lTLIgn_254fEDYuZSBFZzieYhqB8o9a94MWW_DoBG19PThGv_g4ZNeDLmVPHWn6pqL4_7eYZuycK7ehEcZ9b_U3rSAOumjDJ4hzkHvnGkzYJVIcMzM7bbgOP2Axd115NErFfbPF7gW8wAwZ8?purpose=inline)

3. ESP-SR

本地语音唤醒、语音前处理等能力。需要核实 S31 对应模型和组件版本。

[GitHub 源码](https://github.com/espressif/esp-sr?utm_source=chatgpt.com)

[Get Started - ESP32-P4 - — ESP-Video-Components Development Reference latest documentation](https://images.openai.com/static-rsc-4/sapqML4X8ppnQVDRkdvsAJNgIEKXb2B83Ft6fHWzeEFnf3997XyR2YrFq7YZ4yNCDGkkhTBA6_WPLdEXPrKBKvoXBkXSCHx88H9DJknPFULeGwgExujawaaN94t9zAPcJM7yXH00yDfL5_iZ82oin8v5OrY9WgRoOqPt_9nBy2k?purpose=inline)

4. ESP-Video

摄像头驱动和视频采集。第一版暂时不启用。

[GitHub 源码](https://github.com/espressif/esp-video?utm_source=chatgpt.com)

官方 BSP 的示例列表和组件依赖可以在这里查看：[S31-Korvo-1 开发指南](https://github.com/espressif/esp-bsp/blob/master/bsp/esp32_s31_korvo_1/README.md?utm_source=chatgpt.com)。

GitHub+1

# 十、当前方案的工程风险

|风险|等级|处理方式|
|---|---|---|
|S31 新平台的软件兼容性|中|先验证 BSP 和 IDF 版本|
|Codec TDM 配置|高|使用官方配置，16 kHz 起步|
|音频回声|中|测试双麦克风 AEC|
|PSRAM 帧缓存|中|测试实际内存和 LCD DMA|
|SD 卡与照片同步|中|断网、断电恢复测试|
|云端照片隐私|高|权限隔离、选择性上传|
|AI 搜索准确率|中|建立真实照片测试集|
|整机供电|中|高负载测试|

特别注意整机供电：官方文档指出，在高功率扬声器和 USB Host 同时工作时，需要保证输入供电能力，相关场景建议考虑 3A 电源。量产结构还要重新验证供电、扬声器和散热。

Espressif+1

# 十一、最终项目架构决策

我建议把下面这些作为 V1.0 的工程基线。

|项目|最终建议|
|---|---|
|硬件平台|ESP32-S31-Korvo-1 V1.1|
|固件框架|ESP-IDF + 官方 BSP|
|UI|LVGL|
|音频|ES8389 + 双 MIC + 双功放|
|本地存储|MicroSD|
|屏幕|4.3 英寸 800×480|
|网络|Wi-Fi|
|语音唤醒|本地|
|AI 对话|云端|
|照片检索|云端 CLIP + pgvector|
|手机端|微信小程序|
|后端|FastAPI|
|数据库|PostgreSQL|
|照片存储|S3 兼容对象存储|
|隐私策略|本地优先、授权云端 AI|
|摄像头|第一版不启用|

## 十二、下一步：先做 M0，而不是直接写完整产品

我建议先建立一个独立的 `AI-Photo-Frame` 固件工程，基于官方 S31 BSP。

第一轮只完成五项：

1. LCD + LVGL 正常显示。
    
2. MicroSD 浏览 JPEG。
    
3. ES8389 麦克风录音。
    
4. ES8389 双声道扬声器播放。
    
5. Wi-Fi 连接云端。
    

这五项通过后，再进入照片同步和 AI 语音。

尤其建议先把官方 Display, Audio and Photo Example 完整跑通。 它能同时验证这块开发板最重要的三个硬件系统，避免后面把驱动问题和业务问题混在一起。

我的建议是：这块开发板作为软件开发和产品原型的统一基准；等 M0～M3 验证完成，再根据最终产品尺寸和结构设计自己的定制 PCB，不要现在就复制开发板原理图。

这样既能减少硬件试错成本，也能保留后续产品化的自由度。

## GitHub 上值得参考的开源项目

我找到的项目中，有几个与你的需求高度相关，但没有发现一个开箱即用、同时完整实现 AI 照片搜索、语音对讲和手机上传的 ESP32-S3 项目。

因此建议采用多个项目的成熟模块进行组合。

[Make a Digital Photo Album by ESP32 - Hackster.io](https://images.openai.com/static-rsc-4/UDYa6Nxke6-ojAeDVPKjEWzExQdeT7hp-2oB-fJsllLMb-EAn4ACSNaAGYi96FFHOz9jL3eE4rgYSqyuzKU12ngCMqdBCNEBX8COdSm0y-FiGbjp-zsshFLqfPJ3mW_tdJGiXh6yE281RFxDfRJ-EN5xvx6n16p9xtBOQRfWkjM?purpose=inline)

1. ESP32-S3-SD-Gallery

优先研究

GitHub · n-92

参考价值：

- SD 卡照片浏览
    
- LVGL 图形界面
    
- 大尺寸 JPEG 缩放
    
- PSRAM 图片缓存
    
- 800×480 屏幕显示
    

[查看源码](https://github.com/n-92/ESP32-S3-SD-Gallery?utm_source=chatgpt.com)

GitHub

[ESP32-S3-PhotoPainter 7.3inch E6 Full Color E-paper Display With Solid Wood Photo Frame, Ultra-long Standby, 800 × 480 Resolution, Battery Optional](https://images.openai.com/static-rsc-4/bspGBStVyKIFAZ9c4uyyF2i_sZ5zb0NOJwRb3BgcBHYcf9NWUEnMG61XregiR61-QLvFIiBwtYw2ifmn0-ID-A6G_5y-EU5qeFXzFnWFi3Du-foDFvDUbG81xCwFsMZifW8ewxzPmB2CpPtlZW8qL57-coa8xInVW7IbUx93vnc?purpose=inline)

2. ESP32-Smart_frame

手机上传方案参考

GitHub · maomao725

参考价值：

- 微信小程序上传照片
    
- FastAPI 服务端
    
- 设备绑定
    
- ESP32 自动获取照片
    
- 手机与相框之间的通信架构
    

[查看源码](https://github.com/maomao725/ESP32-Smart_frame?utm_source=chatgpt.com)

GitHub

[m5-docs](https://images.openai.com/static-rsc-4/0EVR9X5BPSpPD1LqLWyM1PkMrXdQFWe3myB7D4uuXF3jp5iuwxsUSmxqIlE7DAHgVBDQVfIMzUsVTVpjPla36izrUjm5iATF0_lPLuB1XA5TGgAzAZpI_TEOPvxsKGmRIP2S_0umqRY7dxIYBN8J8L5blHjlLbua4h03OdSrpJw?purpose=inline)

3. CYD-PhotoFrame

GitHub · Grey-Lancaster

参考价值：

- 照片轮播
    
- 手机网页上传
    
- Wi-Fi 配置
    
- 文件管理
    
- 图片显示和解码
    

[查看源码](https://github.com/Grey-Lancaster/CYD-PhotoFrame?utm_source=chatgpt.com)

GitHub

[Jottacloud Personal Unlimited - 1 User - 1 Year](https://images.openai.com/static-rsc-4/6KrpGpRL02sPXgoV2xhnUc3d9VyQtaWQOUvv92_NHkjP1xKsvQt0Aku7Rr-R7DKAIFiAXifPbGXUUREzbDY-q-CJ_LJJMeoYbwEvqQwKETpmaPepK6OkY2dUqZDIlF5E1Wv7qOf8D0bYQ3lQ5rDN7U4S9QltNzx2Gkk4bRIxmDo?purpose=inline)

4. Hive — Local-first AI Photo Library

AI 检索重点参考

GitHub · mohaneddz

参考价值：

- CLIP 语义照片搜索
    
- 人脸识别
    
- OCR
    
- 照片自动分类
    
- 自然语言照片查询
    

它运行在桌面端，不是 ESP32 固件，但其照片索引和语义搜索思路非常值得借鉴。

[查看源码](https://github.com/mohaneddz/Hive?utm_source=chatgpt.com)

GitHub

[WAVESHARE ESP32-S3 AI Smart Speaker Development Board Dual-Mic Noise Reduction Echo Cancellation Surround RGB Light Effect | Fruugo AU](https://images.openai.com/static-rsc-4/VWyxxIfvefSwDPSaRDOTVMAmu4Rhg-gRUHlRkFEO_PZQmsSpmVoWGYnOnfRxSoyX5zC8pQYD7ONO96OaURSnBlJfbh7vgkh61C-ctvVaciX3xKSYZ1B-ACdHLEFG3Sk09Wej9rZ9AFZuL2dUbXiRacnv_DLLedqYVZJSRukjKAs?purpose=inline)

5. ESPHome 2-way Intercom

语音对讲重点参考

GitHub · AngeloDL90

参考价值：

- ESP32-S3 全双工音频
    
- UDP 音频传输
    
- WebRTC
    
- AEC 回声消除
    
- 手机与设备远程通话
    

[查看源码](https://github.com/AngeloDL90/esphome-intercom?utm_source=chatgpt.com)

GitHub

另外还有两个 AI 相册项目值得看：

- [Photo AI](https://github.com/dalhaqq/photo-ai?utm_source=chatgpt.com)：CLIP、BLIP、FAISS、自动描述、照片检索。
    
    GitHub
    
- [LocalLens](https://github.com/pratik-shivnani/LocalLens?utm_source=chatgpt.com)：本地照片管理、人脸识别和自然语言搜索。
    
    GitHub
    

## 四、YouTube 视频参考

目前搜索到的资料中，没有确认一个完全符合全部需求的成品演示。建议按下面几个方向观看，分别研究硬件实现和软件交互。

ESP32-S3 AI Photo Frame

[YouTube：ESP32-S3 AI 电子相册](https://www.youtube.com/results?search_query=ESP32-S3+AI+Photo+Frame&utm_source=chatgpt.com)

ESP32-S3 Voice Assistant

[YouTube：ESP32-S3 语音助手](https://www.youtube.com/results?search_query=ESP32-S3+AI+Voice+Assistant+INMP441+MAX98357A&utm_source=chatgpt.com)

ESP32 Full Duplex Intercom

[YouTube：ESP32 双向语音对讲](https://www.youtube.com/results?search_query=ESP32-S3+Full+Duplex+Voice+Intercom+WebRTC&utm_source=chatgpt.com)

AI Semantic Photo Search

[YouTube：AI 语义照片检索](https://www.youtube.com/results?search_query=AI+Semantic+Photo+Search+CLIP+Google+Photos&utm_source=chatgpt.com)





