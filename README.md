# Hei Mao Pod

Hei Mao Pod 是一台基于 **ESP32-P4** 的 460×460 便携多媒体播放器：可以本地播放音乐、视频、图片和电子书，提供时钟/番茄钟/闹钟、拍照、锁屏动画、自定义壁纸、触觉反馈、USB 声卡、蓝牙音频、Wi-Fi 联网，以及连接电脑 DSH 的监控和语音输入功能。

本仓库包含：

- P4 主固件（`main/`）
- ESP32-U4WDH 蓝牙/Wi-Fi 协处理器固件（`u4_a2dp/`）
- DSH 设备桥接插件（`dsh-device-bridge/`）
- Windows 媒体转换工具（`HEI_MAO_POD_TOOL/`）
- 媒体索引脚本和主机回归测试

**不包含** PCB、原理图、外壳、物料清单或生产文件；硬件复刻请参考本文的引脚和注意事项自行设计。DSH 语音识别使用的本地 faster-whisper 服务也不在仓库内，需要单独部署。

> **当前分支说明**
>
> 当前 `feature/combined-mic-speaker-module` 分支把扬声器和麦克风整合为一个 **MAX98357A + SPK0838HT4H-1 组合音频模块**，并等待新板实板验证；旧的独立扬声器/麦克风模块在该分支不再单独支持。`main` 分支仍保留旧独立模块方案。固件版本：P4 **1.3.4** / U4 **1.2.2**。

---

## 1. 功能一览

- **音乐**：MP3、FLAC、PCM WAV；每个文件夹是一首歌，支持同名封面 `.jpg` 和歌词 `.lrc`。
- **视频**：460×460 裸 MJPEG，可选同名 WAV 音轨；支持 `.vix` 索引精确拖动。
- **图片/壁纸**：浏览 `MEDIA/cam` 和 `MEDIA/pictures` 下的 JPEG；支持缩略图、全屏查看和自定义壁纸。
- **电子书**：UTF-8 TXT、可选封面，自动保存阅读进度。
- **时钟**：番茄钟（拖动圆盘选择时长）、5 组按星期重复的 RTC 闹钟。
- **拍照**：OV5647 实时预览、单张 1920×1080 JPEG 保存、DW9714P 点击自动对焦；不支持录像。
- **锁屏**：60fps MJPEG 动画、时间/日期/星期、触摸/电源键/抬手唤醒。
- **触觉**：DA7280 线性马达，按钮、开关、滚轮/滑条、通知、计时/闹钟、开关机和充放电都有震动反馈。
- **蓝牙音频**：U4 提供 Classic BT A2DP Source，可把音乐/视频音轨转发到蓝牙耳机或音箱。
- **Wi-Fi**：U4 提供 2.4 GHz Wi-Fi STA；设置页可扫描配网、保存最近一个网络并自动重连。
- **USB 声卡**：P4 原生 USB 高 speed UAC2，固定 96 kHz / 24-bit 立体声（无麦克风）。
- **DSH 监控**：在电脑 DSH 上查看/操作根会话的步骤、审批和选项问答；支持设备端停止与任务结束提醒。
- **语音输入**：配合组合音频模块和电脑本地 faster-whisper 服务，把语音识别文字发送给 DSH 会话。
- **OTA**：从 SD 卡更新 P4/U4 固件。

---

## 2. 硬件与引脚（复刻参考）

### 2.1 主要器件

| 部分 | 型号/说明 |
| --- | --- |
| 主控 | ESP32-P4，32 MB PSRAM，32 MB Flash |
| 显示 | CO5300 MIPI-DSI，460×460 RGB565，TE=GPIO23；实测 DPI 16 MHz / lane 320 Mbps |
| 触摸 | CST820 电容触摸，I2C0 |
| 协处理器 | ESP32-U4WDH，4 MB Flash，SDIO slave；蓝牙 A2DP + Wi-Fi + DSH 转发 |
| DAC/耳放 | CS43131（I2S slave，MCLK 由 P4 GPIO46 输出） |
| 音频扩展模块 | **MAX98357A 扬声器 + SPK0838HT4H-1 PDM 麦克风组合模块**（当前分支） |
| 触觉 | DA7280 + 默认 137 Hz LRA（旧款 176 Hz 参数可在编译时选择） |
| 电源管理 | AXP2101（电池、充电、VBUS、DCDC/ALDO） |
| 摄像头 | OV5647 MIPI CSI 2-lane + DW9714P 自动对焦 VCM |
| RTC / IMU / 光线 | PCF85063TP / BMI270 / ALS-PT19 |
| 存储 | microSD，FAT32 |
| USB | P4 原生 USB HS（独立 USB_DM/USB_DP 焊盘） |

### 2.2 关键引脚

| 功能 | 引脚 |
| --- | --- |
| 触摸 I2C0 | SDA=GPIO7，SCL=GPIO8；RST=GPIO5，INT=GPIO6 |
| 触觉 DA7280 | 共用 I2C0，7-bit 地址 `0x4A`；nIRQ 不使用 |
| PMIC AXP2101 | I2C1：SDA=GPIO48，SCL=GPIO47；IRQ=GPIO10；地址 `0x34` |
| DAC CS43131 | I2C1：SDA=GPIO48，SCL=GPIO47；BCLK=GPIO51，WS=GPIO50，DIN=GPIO49，MCLK=GPIO46，RESET=GPIO52，INT=GPIO53 |
| RTC PCF85063TP | I2C1，INT=GPIO11，地址 `0x51` |
| BMI270 | I2C1，INT=GPIO12，地址 `0x68` |
| OV5647 / VCM | SCCB I2C1 地址 `0x36`，VCM `0x0C/0x18`；CSI 2-lane |
| 环境光 | GPIO22（ADC） |
| 音量键 | 音量+=GPIO35，音量-=GPIO34（低有效） |
| SD 卡 | SDMMC slot0，卡检测 GPIO45 |
| U4 SDIO | CLK=GPIO18，CMD=GPIO19，D0..D3=GPIO14..17；CHIP_PU=GPIO54 |
| USB | 专用 USB_DM/USB_DP 焊盘，不是 GPIO49/50 |

### 2.3 扩展音频模块（组合模块，当前分支）

IO27~IO31 在音频模块和摄像头模块之间复用，**同一时间只能插一种模块**，只在开机时识别一次：

| 引脚 | 组合音频模块（MAX98357A + SPK0838） |
| --- | --- |
| IO27 | MAX98357A DIN |
| IO28 | MAX98357A BCLK；模块上 10 kΩ 上拉到 3.3 V，同时用于识别 |
| IO29 | MAX98357A LRCLK |
| IO30 | SPK0838 麦克风 DATA |
| IO31 | SPK0838 麦克风 CLK |
| SD_MODE | 模块上用 634 kΩ 上拉到 3.3 V，固定选择 `(L/2 + R/2)` 常使能 |
| SELECT | 模块内接地（左声道） |

说明：

- MAX98357A 没有软件关断控制，静止/停止时靠停止 BCLK 自动 standby；扬声器路由最高支持 96 kHz，插耳机时 CS43131 可支持到 192 kHz。
- 麦克风 PDM 使用 I2S0，本地播放固定在 I2S1；两者可同时工作。
- 摄像头模块使用 IO28 10 kΩ 下拉识别，IO27/IO29 在摄像头模块下不要由 P4 驱动；摄像头和音频模块不能同时插。
- 旧独立扬声器/麦克风模块与本分支不兼容，详见 `docs/MICROPHONE_SPK0838.md`。

### 2.4 电源与硬件注意事项

- CS43131 的 MCLK/BCLK/WS/DIN 需要 3.3 V→1.8 V 电平转换；DAC 侧不保留 24.576 MHz 有源晶振。
- AXP2101：DCDC4 供 DAC 1.8 V，ALDO3 供 U4 3.3 V；DCDC1 是系统 3.3 V 主供电，由硬件/eFuse 常开，**固件不配置 DCDC1**。
- DA7280 由系统 3.3 V 常供电，挂在触摸 I2C0 上。
- 摄像头模块的 IO27（CLK）和 IO29（GPIO1/EN）已硬件上拉并与 P4 断开，固件禁止操作这两个脚。
- U4 的首次烧录/救砖需要 3.3 V USB-TTL 接 U4 UART0，并按文档短接 IO2、GPIO0、CHIP_PU 测试点；U4 的 4-bit SDIO 需要 eFuse 固定 3.3 V Flash 供电（详见 `docs/BLUETOOTH_U4.md`）。
- 屏幕 DPI 不要超过实测可用的 16 MHz / lane 320 Mbps。

---

## 3. SD 卡与媒体准备

使用 **FAT32** SD 卡（不支持 exFAT），建议 32/64 KiB 簇；单文件不能超过 4 GiB−1。

```text
HEI_MAO_POD_SYS/
├── MUSIC/
│   └── 歌曲文件夹/
│       ├── song.flac / song.mp3 / song.wav
│       ├── song.jpg          # 可选封面
│       └── song.lrc          # 可选歌词
├── BOOKS/
│   └── 书名/
│       ├── book.txt          # UTF-8
│       └── cover.jpg         # 可选
├── MEDIA/
│   ├── cam/                  # 相机照片和图片浏览
│   ├── pictures/             # 其他图片/壁纸素材
│   ├── video/
│   │   └── 视频名_24fps/
│   │       ├── 视频名_24fps.mjpeg
│   │       ├── 视频名_24fps.wav    # 可选
│   │       └── 视频名_24fps.vix    # 可选，精确拖动
│   └── lock_scr/000.mjpeg    # 可选锁屏动画
├── BIN/                      # P4/U4 OTA 固件
└── .hmcache/                 # 自动生成的缓存，可删除
```

- 音乐：每个一级文件夹是一首歌，文件夹名显示为标题；音频取 `.mp3/.flac/.wav`，封面和歌词要与音频同主名；MP3 支持 32/44.1/48 kHz 16-bit，FLAC 最高 24-bit/96 kHz，WAV 支持 PCM 16/24/32-bit、单/双声道、32~192 kHz（176.4 kHz 未单独验证）；不做重采样，不支持格式会报错。
- 图片：支持 baseline JPEG，不支持 PNG、HEIC、progressive JPEG；`cam`/`pictures` 目录每层最多 4096 张；普通图片推荐 460×460，也支持相机 1920×1080 等原生尺寸等比显示；壁纸必须为 460×460 JPEG。
- 电子书：UTF-8 TXT，最大 8 MiB；封面推荐 280×400 baseline JPEG，最大 512 KiB。
- 视频：一个视频一个文件夹，文件夹名与 `.mjpeg` 同名且必须带 `24fps`/`30fps`/`60fps`；视频为 460×460 baseline MJPEG；同名 WAV 使用 PCM 16/24/32-bit 单/双声道。建议用 PC 工具自动生成视频、音轨和 `.vix`。
- 锁屏动画：`MEDIA/lock_scr/000.mjpeg`，460×460、60fps、≤4 秒、≤4 MiB；替换后重启，固件会导入 Flash，之后无 SD 卡也会播放。

### PC 媒体转换工具（推荐）

`HEI_MAO_POD_TOOL/` 是 Windows 图形工具，用来把视频、封面、图片、锁屏动画转换成设备支持的格式：

- 需要自行安装 **FFmpeg**（`ffmpeg` 和 `ffprobe` 能在命令行运行），工具不打包 FFmpeg。
- 已打包的 exe 不需要安装 Python；从源码运行需要 Python 3.10+（带 Tkinter）。
- 界面支持五种模式：**视频转换**（自动生成 MJPEG + WAV + `.vix`）、**音乐封面**（240×240）、**电子书封面**（280×400）、**普通图片**（460×460）、**锁屏动画**（460×460 60fps）。
- 打包或运行前先看 `HEI_MAO_POD_TOOL/README.md`；在 `HEI_MAO_POD_TOOL` 目录执行 `.\build_exe.bat` 可生成 `dist\HeiMaoPodVideoTool.exe`。

如果不使用工具，视频转换示例（24fps）：

```powershell
ffmpeg -i "原视频.mp4" -vn -acodec pcm_s16le -ar 48000 -ac 2 "名称_24fps.wav"
ffmpeg -i "原视频.mp4" -vf "scale=460:460:force_original_aspect_ratio=decrease,pad=460:460:(ow-iw)/2:(oh-ih)/2:black" -r 24 -c:a copy "中间_24fps.mp4"
ffmpeg -i "中间_24fps.mp4" -r 24 -q:v 1 -an "名称_24fps.mjpeg"
python scripts\mjpeg_index.py "完整路径\名称_24fps.mjpeg"
```

把生成的 `.mjpeg`、`.wav`、`.vix` 放进同名文件夹 `MEDIA/video/名称_24fps/`。

---

## 4. 日常使用

### 4.1 手势与按键

- 左边缘向右滑：打开模式栏（音乐/视频/图片/电子书/USB 声卡/时钟/DSH 监控/拍照）；拍照入口只在开机检测到摄像头时显示。
- 右边缘向左滑：打开声光栏（亮度、音量、静音、自动亮度）。
- 顶部状态栏向下滑：打开设置。
- 音乐页上滑打开歌曲列表；音乐页左右滑切歌；点击封面切换封面/歌词。
- 时钟页左右滑切换番茄钟/闹钟；锁屏页上滑解锁；设置页从底部上滑收起。
- 电源键短按：亮屏进入锁屏，暗屏唤醒；锁屏空闲 10 秒变暗并进入 Light-sleep（未播放时）。
- 长按电源键约 6 秒：弹出关机/重启/取消；持续按住 10 秒：AXP2101 硬件强制断电。
- 音量键 GPIO35/34：短按 ±5，长按连续调节；暗屏播放时也可以调节音量，不点亮屏幕。

### 4.2 设置页

设置网格包含：

- **无线网络**：短按开关，长按进入配网/扫描页；保存最近一个成功连接的网络，可长按已保存卡片取消保存；只支持 2.4 GHz 开放/WPA/WPA2。
- **蓝牙**：短按开关，长按进入扫描/连接/配对设备页；保存最近配对设备；开启蓝牙会关闭 Wi-Fi。
- **姿态感应**：计步、抬手亮屏开关（开关意图保存，步数/温度不持久化）。
- **时钟**：设置 RTC 时间/日期/星期。
- **锁屏和壁纸**：防误触开关、壁纸选择/保存、锁屏设置。
- 标题右侧显示 `V<P4版本>(<U4版本>)`。

### 4.3 拍照

- 只支持 OV5647 + DW9714P；模块需开机时插好，不支持热插拔。
- 点击画面自动对焦（白/绿/红框表示对焦中/成功/失败）；底部白色快门拍照，保存到 `MEDIA/cam/` 的原生 1920×1080 JPEG。
- 进入拍照页会暂停本地音乐，退出后恢复；不支持录像、闪光灯和手动曝光。

### 4.4 DSH 监控

1. 设备连接 Wi-Fi，进入“DSH 监控”模式，保持屏幕点亮未锁屏。
2. 在 DSH Desktop 安装 `dsh-device-bridge/` 插件并重启 DSH；在插件设备控制台搜索设备并发起配对，设备弹窗确认。
3. 页面会显示当前根会话的用户消息、步骤/耗时、编辑行数、最终回答；支持审批（允许本次/拒绝）、选项问答、停止本轮、任务结束震动提醒。
4. 锁屏、熄屏、切走模式或 Wi-Fi 断开时会暂停网络连接；恢复条件后插件自动重连。
5. 配对信息保存在设备 NVS，切换/锁屏不丢失。

> DSH 链路是**明文局域网 TCP/UDP**，没有 TLS 或加密，只应在受信任的家庭/实验室局域网使用，不要把 TCP 47321 暴露到公网。

### 4.5 语音输入（DSH 监控）

需要当前分支的组合音频模块（麦克风）和电脑上运行的本地 faster-whisper sidecar：

1. 设备已连接电脑且 DSH 会话空闲时，右侧圆形按钮显示话筒图标；点击进入语音模式。
2. 按住下方话筒键说话，松开后自动上传识别；再次按住可继续识别，文字会**追加**到已有草稿后面；支持退格、发送和光标编辑。
3. 点击空白处/锁屏可收起语音模式但保留草稿；点击发送并提交成功后才清空草稿。
4. 识别由电脑本地 faster-whisper sidecar 完成；设备只发送 16 kHz 单声道 μ-law WAV，不把音频发到外网。

---

## 5. 蓝牙、Wi-Fi、USB 声卡与触觉

- **蓝牙**：U4 提供 A2DP Source，可把音乐和视频音轨转发到蓝牙耳机/音箱；A2DP 延迟约 150–300 ms，视频建议用本机扬声器/耳机；无音频约 5 秒后会暂停媒体流省电；蓝牙和 Wi-Fi 互斥，默认关闭。
- **Wi-Fi**：U4 提供 2.4 GHz STA；状态栏图标在拿到 IP 后显示；打开时自动连接已保存网络；与蓝牙互斥，不持久化开关状态。
- **USB 声卡**：左侧模式栏进入；固定 96 kHz/24-bit 立体声，无麦克风；Windows 10 1703+ 或 Linux UAC2；进入模式会暂停本地音乐，连接 PC 时充电电流临时降到约 300 mA。
- **触觉**：固定 137 Hz + 反相刹车波形；点击按下/松开、开关、滚轮/滑条/键盘棘轮、通知、计时/闹钟、开关机和插拔充电器都有对应震动；列表滚动、页面切换、环境光自动亮度不触发。

---

## 6. 构建、烧录与 OTA

### 6.1 P4 主固件

要求：ESP-IDF **v5.5.4**、ESP32-P4 最小芯片修订 3.0、32 MB Flash/PSRAM。

```bash
idf.py set-target esp32p4
idf.py build
idf.py -p COMx flash monitor
```

输出 `build/Hei_Mao_Pod-Host.bin`。首次烧录、分区表变化或使用新工程名时必须完整 `idf.py flash`，不能只烧 app；分区表与 OTA 槽约束见 `docs/FIRMWARE_UPDATE.md`。

### 6.2 U4 协处理器固件

```bash
cd u4_a2dp
idf.py set-target esp32
idf.py build
idf.py -p COMx flash monitor
```

输出 `u4_a2dp/build/Hei_Mao_Pod-Copr.bin`，当前 U4 版本 **1.2.2**。U4 首次烧录/救砖需要 3.3 V USB-TTL 接 UART0 并按 `docs/BLUETOOTH_U4.md` 处理 IO2/GPIO0/CHIP_PU；4-bit SDIO 需要 eFuse 固定 3.3 V Flash 供电（`espefuse set_flash_voltage 3.3V`，一次性不可逆）。详细操作和风险以 `docs/BLUETOOTH_U4.md`、`docs/U4_OTA.md` 为准。

### 6.3 SD 卡 OTA

- 把 `Hei_Mao_Pod-Host.bin` / `Hei_Mao_Pod-Copr.bin` 放入 SD 卡 `HEI_MAO_POD_SYS/BIN/`。
- 开机扫描；只有版本号严格更高才弹窗提示。确认后先更新 U4（需要时）再更新 P4。
- U4 更新必须在蓝牙和 Wi-Fi 都关闭时进行；U4 两个 OTA 槽都损坏时只能 UART 恢复。
- 不支持 bootloader/分区表 OTA；首次启用 OTA 或工程名变化时必须先用 USB 完整烧录一次。P4 OTA 后如再用 USB 烧录，需要先擦 `otadata`（见 `docs/FIRMWARE_UPDATE.md`）。

---

## 7. DSH 插件与本地语音服务部署

### 7.1 DSH 插件（`dsh-device-bridge/`）

- 当前插件版本 `0.10.0`，纯 Node.js ESM，无 npm 依赖、无需构建；在 DSH Desktop 插件管理里添加该目录的绝对路径并重启 DSH。
- 针对 DSH Desktop `0.2.2-rc.1`（Host API `0.2.x`）编写；DSH 升级后可能需要适配接口。
- 插件提供左侧“设备控制台”和本机管理页，可搜索/配对/解除配对/发送模拟测试会话；详细安装、配对、协议和环境变量见 `dsh-device-bridge/README.md`。
- 设备与电脑需在同一局域网，允许 UDP 47320（发现）和 TCP 47321（数据）；明文协议，仅在可信局域网使用。

### 7.2 本地 faster-whisper sidecar

语音识别服务不随本仓库分发，需要部署在运行 DSH 插件的电脑上（默认示例目录 `F:\PROJECT\HEI_MAO_POD_2\dsh-whisper`，可由插件环境变量 `DSH_DEVICE_BRIDGE_WHISPER_DIR` 指向其他位置）：

- 推荐环境：Python 3.11 虚拟环境 + `faster-whisper` + `CTranslate2` + `FastAPI/Uvicorn` + NVIDIA GPU（CUDA float16，`large-v3-turbo` 本地模型）；CPU/`int8` 也能运行但明显更慢。
- 服务只监听 `127.0.0.1:9000`，提供 `GET /health` 和 `POST /v1/audio/transcriptions`（multipart `file`、`language`、`response_format`）。插件会在第一次语音输入时按需启动 `start-whisper.ps1`，DSH 插件退出时停止自己启动的实例；不会开机自启。
- 手动启动/停止：

  ```powershell
  powershell -NoProfile -ExecutionPolicy Bypass -File F:\PROJECT\HEI_MAO_POD_2\dsh-whisper\start-whisper.ps1
  powershell -NoProfile -ExecutionPolicy Bypass -File F:\PROJECT\HEI_MAO_POD_2\dsh-whisper\stop-whisper.ps1
  ```

- 当前部署默认开启 Silero VAD（过滤静音，空录音返回“没有识别到语音”）和简体中文标点提示词（可用 `WHISPER_PROMPT=off` 关闭对比）；修改 sidecar 后必须先停止再启动。调试日志在 `dsh-whisper\logs\whisper-server.log`，接口细节和常见问题见 `docs/DSH_VOICE_WHISPER.md`。

---

## 8. 复刻注意事项

1. 当前固件要求 **P4 输出 MCLK 到 CS43131 XTI**（GPIO46 经电平转换），DAC 侧不含有源晶振；旧板 DAC master 硬件不适用。
2. U4 供电、SDIO 上拉、UART 下载测试点和 eFuse 是复刻重点；尤其 IO2/DAT0 上拉会阻止首次 UART 下载，需按 `docs/BLUETOOTH_U4.md` 留测试点。
3. 扩展模块插座只有 IO27~IO31：音频组合模块和摄像头模块互斥；摄像头模块的 IO27/IO29 必须保持不接 P4 驱动状态。
4. I2C0（触摸/DA7280）和 I2C1（PMIC/CS43131/RTC/BMI270/摄像头）不要混用；USB 专用焊盘不要与 GPIO49/50 混淆。
5. 字体在 `font/`，自定义中文歌名/书名缺字时需要用 LVGL 字体工具重新生成并更新字体分区。
6. SD 卡必须是 FAT32，建议 32/64 KiB 簇；不支持 exFAT。
7. 仓库不包含 PCB/原理图/外壳/认证文件；以上引脚来自固件配置，不替代完整电气设计。

---

## 9. 已知限制

- 视频只支持 460×460 裸 MJPEG，不支持 MP4/H.264/HEVC；图片只支持 baseline JPEG；电子书只支持 UTF-8 TXT。
- FLAC 最高 24-bit/96 kHz，WAV 最高 32-bit/192 kHz；176.4 kHz 未单独验证；不支持静默重采样、float/ADPCM/A-law 等格式。
- 组合音频模块的扬声器路由最高 96 kHz；176.4/192 kHz WAV 需使用 CS43131 耳机路由。
- 蓝牙与 Wi-Fi 只能二选一；Wi-Fi 仅 2.4 GHz 开放/WPA/WPA2；蓝牙 A2DP 延迟较高，不建议用于视频同步监听。
- USB 声卡固定 96 kHz/24-bit、无麦克风；不支持 192 kHz。
- 拍照仅支持 OV5647 单张拍照和点击对焦，不支持录像、变焦、闪光灯；扩展模块只能在开机识别，不能热插拔。
- 当前分支组合音频模块尚待新板实测；旧独立扬声器/麦克风模块不再支持。
- DSH 大文本/发送步骤时锁屏再打开，仍偶发内存压力、Wi-Fi 断开或 SD 卡掉线的问题正在继续排查（已有缓解）；DSH 链路为明文，仅限受信任局域网。
- 本地语音 sidecar 需要电脑自带 GPU 环境和额外部署，不包含在仓库内。
- 本项目不是消费级认证成品，使用和复刻风险自担。

---

## 10. 技术文档与许可

- 技术细节、寄存器、协议、调参记录和测试限制主要在仓库工作区的 `AGENTS.md` 和 `docs/` 中：
  - `docs/DSH_VOICE_WHISPER.md`：DSH 监控、语音输入、本地 Whisper 服务
  - `docs/WIFI_STA.md`：Wi-Fi、DSH 网络、稳定性修复与诊断
  - `docs/CS43131_AUDIO.md`：音频链路、格式上限与时钟方案
  - `docs/BLUETOOTH_U4.md`：U4 协处理器、蓝牙/Wi-Fi、烧录与 OTA
  - `docs/MICROPHONE_SPK0838.md`：组合音频模块与麦克风
  - `docs/HAPTIC_DA7280.md`：触觉马达与波形
  - `docs/CAMERA_OV5647.md`：摄像头与自动对焦
  - `docs/FIRMWARE_UPDATE.md`、`docs/U4_OTA.md`：固件 OTA
  - `docs/PMIC_AXP2101.md`、`docs/POWER_OFF_PERSISTENCE_PLAN.md`：电源与关机持久化
- 第三方组件：ESP-IDF、LVGL、`esp_audio_codec`、minimp3、`usb_device_uac`、`esp_serial_slave_link`、Bosch BMI270 SensorAPI、Source Han Sans/Montserrat 字体、Python/Tkinter、PyInstaller（仅打包）以及本地部署的 faster-whisper/CTranslate2 等；各组件和字体保留原始许可证/版权声明。
- PC 媒体工具不打包 FFmpeg，用户需自行安装并遵守所用 FFmpeg 构建的许可证。
- 本仓库目前未附带统一的 P4/U4 项目许可证文件；对外发布前请由维护者补充明确的开源许可证。
