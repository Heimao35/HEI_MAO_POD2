# Hei Mao Pod

Hei Mao Pod 是一台基于 **ESP32-P4** 的 460×460 便携多媒体播放器：支持本地音乐、视频、图片、电子书、时钟/番茄钟/闹钟、拍照、锁屏动画、自定义壁纸、触觉反馈、USB 声卡、蓝牙音频、Wi-Fi 联网，以及连接电脑 DSH 的监控和语音输入。

本仓库包含：

- P4 主固件（`main/`）
- ESP32-U4WDH 蓝牙/Wi-Fi 协处理器固件（`u4_a2dp/`）
- DSH 设备桥接插件（`dsh-device-bridge/`）
- DSH 本地语音识别 sidecar 源码（`dsh-whisper/`，不含 Python 虚拟环境和模型权重）
- Windows 媒体转换工具（`HEI_MAO_POD_TOOL/`）
- 媒体索引脚本和主机测试

**不包含** PCB、原理图、外壳、物料清单、认证文件；硬件复刻请按本文的引脚和注意事项自行设计。DSH 本地语音服务需按第 8.2 节在电脑上额外部署。

> **固件版本**：P4 **1.3.4** / U4 **1.2.2**。扩展模块插座支持摄像头模块与组合音频模块二选一，详见第 3 章。

---

## 1. 功能一览

- **音乐**：MP3、FLAC、PCM WAV；每个文件夹是一首歌，支持同名封面 `.jpg` 和歌词 `.lrc`。
- **视频**：460×460 裸 MJPEG，可选同名 WAV 音轨；支持 `.vix` 索引精确拖动。
- **图片/壁纸**：浏览 `MEDIA/cam` 和 `MEDIA/pictures` 下的 JPEG；支持缩略图、全屏查看和自定义壁纸。
- **电子书**：UTF-8 TXT、可选封面，自动保存阅读进度。
- **时钟**：番茄钟（拖动圆盘选择时长）和 5 组按星期重复的 RTC 闹钟。
- **拍照**：OV5647 实时预览、单张 1920×1080 JPEG 保存、DW9714P 点击自动对焦；不支持录像。
- **锁屏**：60fps MJPEG 动画、时间/日期/星期、触摸/电源键/抬手唤醒。
- **触觉**：DA7280 线性马达，按钮、开关、滚轮/滑条、键盘、通知、计时/闹钟、开关机和充放电都有震动反馈。
- **蓝牙音频**：U4 提供 Classic BT A2DP Source，可把音乐/视频音轨转发到蓝牙耳机或音箱。
- **Wi-Fi**：U4 提供 2.4 GHz Wi-Fi STA；设置页可扫描配网、保存最近一个网络并自动重连。
- **USB 声卡**：P4 原生 USB 高 speed（HS）UAC2，固定 96 kHz / 24-bit 立体声，无麦克风。
- **DSH 监控**：在电脑 DSH 上查看/操作根会话的步骤、审批和选项问答，支持设备端停止和任务结束提醒。
- **语音输入**：配合组合音频模块和电脑本地 faster-whisper sidecar，识别文字经用户确认后发送给 DSH 会话。
- **OTA**：从 SD 卡更新 P4/U4 应用固件。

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
| 扩展模块插座 | IO27~IO31；二选一：OV5647 + DW9714P 摄像头模块，或 MAX98357A + SPK0838HT4H-1 组合音频模块（见第 3 章） |
| 触觉 | DA7280 + 默认 137 Hz LRA（旧款 176 Hz 参数可在编译时选择） |
| 电源管理 | AXP2101（电池、充电、VBUS、DCDC/ALDO） |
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
| 扩展模块 | IO27~IO31（摄像头模块/组合音频模块二选一，识别与引脚见第 3 章） |
| 环境光 | GPIO22（ADC） |
| 音量键 | 音量+=GPIO35，音量-=GPIO34（低有效） |
| SD 卡 | SDMMC slot0，卡检测 GPIO45 |
| U4 SDIO | CLK=GPIO18，CMD=GPIO19，D0..D3=GPIO14..17；CHIP_PU=GPIO54 |
| USB | 专用 USB_DM/USB_DP 焊盘，不是 GPIO49/50 |

### 2.3 电源与硬件注意事项

- CS43131 的 MCLK/BCLK/WS/DIN 需要 3.3 V→1.8 V 电平转换；DAC 侧不保留 24.576 MHz 有源晶振。
- AXP2101：DCDC4 供 DAC 1.8 V，ALDO3 供 U4 3.3 V；DCDC1 是系统 3.3 V 主供电，由硬件/eFuse 常开，**固件不配置 DCDC1**。
- DA7280 由系统 3.3 V 常供电，挂在触摸 I2C0 上。
- 屏幕 DPI 不要超过实测可用的 16 MHz / lane 320 Mbps。
- 扩展模块插座及摄像头/音频模块的硬件与软件约定见第 3 章。

---

## 3. 扩展模块系统

设备预留一个扩展模块插座，复用 **IO27~IO31**（以及摄像头模块使用的 MIPI CSI/I2C1 走线），当前支持两种二选一的模块，**同一时间只能插入一个**：

| 模块 | 组成 | 主要功能 |
| --- | --- | --- |
| 摄像头模块 | OV5647 + DW9714P 自动对焦 VCM | 实时预览、点击自动对焦、单张 1920×1080 JPEG 拍照 |
| 组合音频模块 | MAX98357A I2S 功放 + SPK0838HT4H-1 PDM 麦克风 | 外放扬声器、DSH 语音输入录音 |

> 旧独立扬声器/麦克风模块不再支持：旧扬声器模块占用 IO30 作为 SD_MODE、IO31 作为检测上拉；旧麦克风模块与组合音频模块识别电平相同但缺少功放，混用会导致路由或功能错误。两旧模块不能与新组合模块混用。

### 3.1 模块识别与引脚复用

扩展模块**只在开机时识别一次**，由 `main/module_manager.c` 的 `module_manager_init()` 完成，之后才初始化对应驱动、设置拍照模式入口、状态栏扬声器图标和 DSH 语音能力。运行期间不再重新探测，**不支持热插拔**；更换模块需完全断电或重启后重新上电。未插入模块时，拍照入口和语音输入不可用，本地音频走板载 CS43131。

两种模块都用 IO28 作为识别脚，但上下拉极性相反：

1. 先把 IO28 配为输入并打开 P4 内部下拉，等待 2 ms：
   - 读到**高电平** → **组合音频模块**（模块侧 10 kΩ 上拉到 3.3 V 压过内部下拉）；随后初始化 MAX98357A 扬声器状态和 SPK0838 麦克风驱动。
2. 否则释放 IO28，再配为输入并打开 P4 内部上拉，等待 2 ms：
   - 读到**低电平** → **摄像头模块**（模块侧 10 kΩ 下拉到 GND 压过内部上拉）；随后等待 100 ms，通过现有 I2C1 初始化 OV5647 与 DW9714P。
3. 否则 → **未插入扩展模块**。

识别结束后释放 IO28 的临时上下拉，避免与模块外部电阻形成持续分压；之后 IO27~IO31 的用途完全由识别出的模块决定：

| 插座引脚 | 摄像头模块（OV5647 + DW9714P） | 组合音频模块（MAX98357A + SPK0838） |
| --- | --- | --- |
| IO27 | 模块 CLK；硬件上拉并与 P4 断开，固件完全不配置/不驱动 | MAX98357A DIN |
| IO28 | 模块 10 kΩ 下拉（开机识别为摄像头） | MAX98357A BCLK；模块 10 kΩ 上拉到 3.3 V（开机识别为音频） |
| IO29 | 模块 GPIO1/使能；硬件上拉并与 P4 断开，固件完全不配置/不驱动 | MAX98357A LRCLK |
| IO30 | 未使用，固件不配置 | SPK0838 麦克风 PDM DATA |
| IO31 | 未使用，固件不配置 | SPK0838 麦克风 PDM CLK |

识别结果对功能的影响：

| 识别结果 | 拍照模式入口 | 本地音频输出 | DSH 语音输入（麦克风） |
| --- | --- | --- | --- |
| 摄像头模块 | 显示 | CS43131（无扩展扬声器） | 不可用 |
| 组合音频模块 | 不显示 | 默认 MAX98357A 外放；插入耳机切 CS43131 | 可用 |
| 无模块 | 不显示 | CS43131 | 不可用 |

### 3.2 摄像头模块（OV5647 + DW9714P）

硬件组成与接线：

- **OV5647 传感器**：SCCB 7-bit 地址 `0x36`，挂在 I2C1（SDA=GPIO48、SCL=GPIO47，与 PMIC、RTC、CS43131、BMI270 共用）；MIPI CSI 2-lane（D0/D1 与 CLK 差分对直连 P4）；模块板载 25 MHz 晶振提供 XCLK，不需要 P4 输出摄像头时钟。
- **DW9714P 自动对焦 VCM（FM50AF 镜头）**：与 OV5647 共用 I2C1，7-bit 地址优先探测 `0x0C`，失败再试 `0x18`；XSD 使能接 OV5647 GPIO0，由传感器寄存器（`0x3002`/`0x3010`/`0x300D`）拉高使能。没有 VCM 时仍可预览/拍照，但点击对焦会提示不支持。
- **插座引脚**：IO28 为模块识别下拉；IO27（模块 CLK）和 IO29（模块 GPIO1/使能）在硬件上已上拉并与 P4 断开，P4 保持复位默认输入，**固件绝不能配置、上下拉或驱动 IO27/IO29**，否则会导致 SCCB 偶发失败；IO30/IO31 未使用，固件也不配置。

开机初始化：

1. 识别到摄像头模块后先等待 100 ms，让模块电源和板载振荡器稳定；
2. 通过现有 I2C1 上的裸 SCCB 适配器探测 OV5647（100 kHz，最后重试可降到 50 kHz 诊断），读取 PID 并初始化 sensor，成功后句柄常驻；
3. 探测 DW9714P VCM（先拉高 OV5647 GPIO0，再探测 `0x0C/0x18`）。

工作配置：

- **预览**：`MIPI_2lane_24Minput_RAW8_800x800_50fps`（实际模块 XCLK 为 25 MHz）；CSI/ISP 输出 800×800，PPA 取中心 736×736 区域（offset 32,32）缩放到 460×460，正好铺满屏幕（避免 PPA 1/16 精度导致 450 像素黑边）；
- **拍照**：切到 RAW10 1920×1080 全幅，P4 硬件 JPEG 质量 85，保存到 `HEI_MAO_POD_SYS/MEDIA/cam/IMG_YYYYMMDD_HHMMSS.jpg`；
- **自动对焦**：点击画面后用 PPA 460×460 绿色梯度评分，VCM 粗扫 `0,15,30,50,95,140,184,224,262,300,350`，再在最佳点 ±32 范围内以步长 8 细扫（DAC 0..1023）；对焦过程不冻结预览；
- **失败恢复**：SCCB 偶发无响应时只复位 I2C 总线并重新读取 PID，不再操作任何 GPIO；CSI 预览/拍照失败会有恢复和重试。

使用方式见第 5.3 节：拍照入口只在开机检测到摄像头时显示；进入拍照页自动暂停本地音乐，退出后恢复；点击画面自动对焦（白/绿/红框表示对焦中/成功/失败），触摸底部白色快门或按音量加键（GPIO35）拍照；不支持录像、闪光灯和手动曝光。

### 3.3 组合音频模块（MAX98357A + SPK0838HT4H-1）

硬件组成与接线：

- **MAX98357A I2S 数字功放**（无 MCLK、无 I2C 控制）：
  - IO27=DIN，IO28=BCLK，IO29=LRCLK，P4 作为 I2S master；
  - IO28 模块侧 10 kΩ 上拉到 3.3 V，既用于开机识别，也作为 BCLK；对 P4 推挽输出无实质影响，仅在 BCLK 低电平时增加约 0.33 mA 静态电流；
  - SD_MODE 在模块侧经 634 kΩ 上拉到 3.3 V，与芯片内部约 100 kΩ 下拉分压约 0.45 V，固定选择 `(L/2 + R/2)` 混合常使能；**没有软件关断控制脚**，不要尝试用 GPIO 控制 SD_MODE；
  - 停止/静音：先将 PCM 数字增益设为 0，再停止 I2S BCLK，MAX98357A 检测不到时钟后自动进入 standby；扬声器路由最高支持 96 kHz（176.4/192 kHz WAV 需使用 CS43131 耳机路由）。
- **SPK0838HT4H-1 PDM 麦克风**：
  - IO30=PDM DATA（接 P4 I2S0 PDM RX），IO31=PDM CLK；SELECT 模块内接地，固定左声道；
  - ESP32-P4 硬件 PDM RX 只能使用 I2S0，因此识别到组合模块时本地播放 TX 固定使用 I2S1（扬声器 IO27~29 与 CS43131 GPIO46/49/50/51 共用 I2S1）；录音与本地播放可同时工作；
  - 采样配置：16 kHz 单声道 16-bit，PDM 时钟 1.024 MHz，硬件 PDM2PCM + 35.5 Hz HPF，4×240 DMA（60 ms）；驱动在 `microphone_module_start()` 时按需创建，语音输入 worker 负责读取/停止；
  - 模块识别后 `microphone_module_is_present()` 恒为真：DSH 监控页显示话筒键，握手时声明 `voice-input` 能力；未识别时不录音、不声明能力。

本地音频路由与耳机：

- **未插耳机**：本地音乐/视频/USB 声卡走 MAX98357A 外放，使用 PCM Q15 数字增益控制音量（蓝牙连接时增益设为 0 静音）；
- **插入耳机**：自动切到 CS43131 耳机输出，并断开/复位 MAX98357A 的 IO27~29 引脚，避免功放继续收到 I2S 信号；拔出耳机时暂停本地播放，蓝牙已连接则继续走蓝牙；
- **蓝牙优先**：蓝牙连接时本地输出静音，但 I2S/DMA 继续作为主时钟；蓝牙断开后恢复到当前耳机/扬声器路由；
- **语音录音**：麦克风 PDM 使用 I2S0，与本地播放 I2S1 互不干扰；DSH 语音输入使用方式见第 5.5 节，电脑端 sidecar 部署见第 8.2 节。

> 排查提示：如果插入耳机后扬声器与耳机同时出声，通常是路由切换时旧 I2S 引脚未断开（ESP-IDF 5.5.4 `i2s_channel_reconfig_std_gpio()` 不会自动清理旧 GPIO 矩阵输出）；当前 `audio_output.c` 通过 `release_i2s_route_gpios()` 在切换后断开并复位旧路由引脚，修改路由逻辑时需保留该处理。音频模块无硬件关断脚，不要通过拉低/拉高 IO30/IO31/IO28 尝试关断功放。

---

## 4. SD 卡与媒体准备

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

每种媒体的要求：

- **音乐**：每个一级文件夹是一首歌，文件夹名显示为标题；音频取 `.mp3/.flac/.wav`，封面和歌词要与音频同主名。MP3 支持 32/44.1/48 kHz 16-bit；FLAC 最高 24-bit/96 kHz；WAV 支持 PCM 16/24/32-bit、单/双声道、32~192 kHz（176.4 kHz 未单独验证）。不做重采样，不支持的格式会报错。
- **封面/歌词**：音乐封面推荐 240×240 baseline JPEG（≤256 KiB）；LRC 为 UTF-8，最大 256 KiB；缺失不影响播放。
- **图片**：支持普通 baseline JPEG，不支持 PNG、HEIC、progressive JPEG；`cam`/`pictures` 每层最多 4096 张，单张最大 2 MiB；普通图片推荐 460×460，也支持相机 1920×1080 等原生尺寸等比显示；壁纸必须为 460×460 JPEG。
- **电子书**：UTF-8 TXT，最大 8 MiB；封面推荐 280×400 baseline JPEG，最大 512 KiB；不支持 GBK/EPUB/PDF。
- **视频**：一个视频一个文件夹，文件夹名与 `.mjpeg` 同名且必须带 `24fps`/`30fps`/`60fps`；视频为 460×460 baseline MJPEG；同名 WAV 使用 PCM 16/24/32-bit 单/双声道。建议用 PC 工具自动生成视频、音轨和 `.vix`。
- **锁屏动画**：`MEDIA/lock_scr/000.mjpeg`，460×460、60fps、≤4 秒、≤4 MiB；替换后重启，固件会导入 Flash，之后无 SD 卡也会播放。

### 4.1 PC 媒体转换工具（推荐）

`HEI_MAO_POD_TOOL/` 是 Windows 图形工具，用来把视频、封面、图片、锁屏动画转换成设备支持的格式：

- 需要自行安装 **FFmpeg**（`ffmpeg` 和 `ffprobe` 能在命令行运行），工具不打包 FFmpeg；`winget install Gyan.FFmpeg` 或从官网下载加入 `PATH` 都可以。
- 已打包的 exe 不需要安装 Python；从源码运行需要 Python 3.10+（带 Tkinter）。在 `HEI_MAO_POD_TOOL` 目录执行 `.\build_exe.bat` 生成 `dist\HeiMaoPodVideoTool.exe`。
- 五种转换类型：
  - **视频转换**：自动生成 460×460 MJPEG、48 kHz/16-bit/立体声 WAV（源有音轨时）和 `.vix` 索引；
  - **音乐封面**：240×240、≤256 KiB；
  - **电子书封面**：280×400、≤512 KiB；
  - **普通图片**：460×460、≤2 MiB，可选居中裁剪或补黑边；
  - **锁屏动画**：460×460、60fps、≤4 秒、≤4 MiB，输出 `000.mjpeg`。
- 详细界面说明、覆盖规则和批量转换规则见 `HEI_MAO_POD_TOOL/README.md`。

如果不使用工具，视频转换示例（24fps）：

```powershell
ffmpeg -i "原视频.mp4" -vn -acodec pcm_s16le -ar 48000 -ac 2 "名称_24fps.wav"
ffmpeg -i "原视频.mp4" -vf "scale=460:460:force_original_aspect_ratio=decrease,pad=460:460:(ow-iw)/2:(oh-ih)/2:black" -r 24 -c:a copy "中间_24fps.mp4"
ffmpeg -i "中间_24fps.mp4" -r 24 -q:v 1 -an "名称_24fps.mjpeg"
python scripts\mjpeg_index.py "完整路径\名称_24fps.mjpeg"
```

把生成的 `.mjpeg`、`.wav`、`.vix` 放进同名文件夹 `MEDIA/video/名称_24fps/`。重新导出视频后要重新生成 `.vix`；索引和文件大小不匹配时会自动忽略索引。

---

## 5. 日常使用

### 5.1 手势与按键

- 左边缘向右滑：打开模式栏（音乐/视频/图片/电子书/USB 声卡/时钟/DSH 监控/拍照）；拍照入口只在开机检测到摄像头时显示。
- 右边缘向左滑：打开声光栏（亮度、音量、静音、自动亮度）。
- 顶部状态栏向下滑：打开设置。
- 音乐页上滑打开歌曲列表；音乐页左右滑切歌；点击封面切换封面/歌词。
- 时钟页左右滑切换番茄钟/闹钟；锁屏页上滑解锁；设置页从底部上滑收起。
- 电源键短按：亮屏进入锁屏，暗屏唤醒；锁屏空闲 10 秒变暗并进入 Light-sleep（未播放时）。
- 长按电源键约 6 秒：弹出关机/重启/取消；持续按住 10 秒：AXP2101 硬件强制断电。
- 音量键 GPIO35/34：短按 ±5，长按连续调节；暗屏播放时也可以调节音量，不点亮屏幕。
- 拍照模式下：音量加键 GPIO35 作为快门，音量减键 GPIO34 无动作；退出拍照模式后恢复普通音量键。

### 5.2 设置页

设置网格包含：

- **无线网络**：短按切换开关，长按进入配网/扫描页；保存最近一个成功连接的网络，长按已保存卡片可取消保存；只支持 2.4 GHz 开放/WPA/WPA2。
- **蓝牙**：短按开关，长按进入扫描/连接/配对设备页；保存最近配对设备；开启蓝牙会关闭 Wi-Fi。
- **姿态感应**：计步、抬手亮屏开关（开关意图保存，步数/温度不持久化）。
- **时钟**：设置 RTC 时间/日期/星期。
- **锁屏和壁纸**：防误触开关、壁纸选择/保存、锁屏设置。
- 标题右侧显示 `V<P4版本>(<U4版本>)`。

### 5.3 拍照

拍照入口只在开机检测到摄像头模块时显示（模块硬件与识别见第 3.2 节）：

- 只支持 OV5647 + DW9714P；模块需开机时插好，不支持热插拔。
- 点击画面自动对焦（白/绿/红框表示对焦中/成功/失败）；触摸底部白色快门或按音量加键（GPIO35）拍照，保存到 `HEI_MAO_POD_SYS/MEDIA/cam/` 的原生 1920×1080 JPEG。
- 进入拍照页会暂停本地音乐，退出后恢复；不支持录像、闪光灯和手动曝光。

### 5.4 DSH 监控

1. 设备连接 Wi-Fi，进入“DSH 监控”模式，保持屏幕点亮未锁屏。
2. 在 DSH Desktop 安装 `dsh-device-bridge/` 插件并重启 DSH；在插件设备控制台搜索设备并发起配对，设备弹窗确认。
3. 页面显示当前根会话的用户消息、步骤/耗时、编辑行数、最终回答；支持审批（允许本次/拒绝）、选项问答、停止本轮，任务结束会震动提醒。
4. 锁屏、熄屏、切走模式或 Wi-Fi 断开时会暂停网络连接；恢复条件后插件自动重连。
5. 配对信息保存在设备 NVS，切换/锁屏不丢失；设备不保存完整会话内容。

> DSH 链路是**明文局域网 TCP/UDP**，没有 TLS 或加密，只应在受信任的家庭/实验室局域网使用，不要把 TCP 47321 暴露到公网。

### 5.5 语音输入（DSH 监控）

需要组合音频模块（麦克风，见第 3.3 节）和电脑上部署好的本地 faster-whisper sidecar；sidecar 由插件在首次识别时按需启动（见第 8.2 节）：

1. 设备已连接电脑且 DSH 会话空闲时，右侧圆形按钮显示话筒图标；点击进入语音模式。
2. 按住下方话筒键说话，松开后自动上传识别；再次按住可继续识别，文字会**追加**到已有草稿后面；支持退格、发送和光标编辑。
3. 点击空白处/锁屏可收起语音模式但保留草稿；点击发送并提交成功后才清空草稿。
4. 录音最短 300 ms、最长 15 秒；识别由电脑本地 faster-whisper sidecar 完成，设备只发送 16 kHz 单声道 μ-law WAV，不把音频发到外网。

---

## 6. 蓝牙、Wi-Fi、USB 声卡与触觉

- **蓝牙**：U4 提供 A2DP Source，可把音乐和视频音轨转发到蓝牙耳机/音箱；A2DP 延迟约 150–300 ms，视频建议用本机扬声器/耳机；无音频约 5 秒后会暂停媒体流省电；蓝牙和 Wi-Fi 互斥，默认关闭。
- **Wi-Fi**：U4 提供 2.4 GHz STA；状态栏图标在拿到 IP 后显示；打开时自动连接已保存网络；与蓝牙互斥，不持久化开关状态。
- **USB 声卡**：左侧模式栏进入；固定 96 kHz/24-bit 立体声，无麦克风；Windows 10 1703+ 或 Linux UAC2；进入模式会暂停本地音乐，连接 PC 时充电电流临时降到 100 mA。
- **触觉**：固定 137 Hz + 反相刹车波形；点击按下/松开、开关、滚轮/滑条/键盘棘轮、通知、计时/闹钟、开关机和插拔充电器都有对应震动；列表滚动、页面切换、环境光自动亮度不触发。

---

## 7. 构建、烧录与 OTA

### 7.1 P4 主固件

要求：

- ESP-IDF **v5.5.4**；
- ESP32-P4 最小芯片修订 **3.0**；
- 32 MB Flash，32 MB PSRAM。

```bash
idf.py set-target esp32p4
idf.py build
idf.py -p COMx flash monitor
```

输出：`build/Hei_Mao_Pod-Host.bin`，当前 `version.txt` 为 **1.3.4**。

- 第一次烧录、修改分区表或更换工程名时必须完整执行 `idf.py flash`，不要只烧 app；
- `scripts/` 下的 CMake 脚本会在构建时生成需要的 DPI/JPEG 补丁，不要直接改安装的 ESP-IDF 或 `managed_components`；
- 如果构建异常或更换工程名，清理 `build/` 后重新 `idf.py set-target esp32p4 && idf.py build`。

### 7.2 U4 协处理器固件

```bash
cd u4_a2dp
idf.py set-target esp32
idf.py build
idf.py -p COMx flash monitor
```

输出：`u4_a2dp/build/Hei_Mao_Pod-Copr.bin`，当前 `u4_a2dp/version.txt` 为 **1.2.2**。U4 是 ESP32-U4WDH：4 MB 片内 3.3 V Flash，无 PSRAM，运行 Classic BT A2DP Source、Wi-Fi STA 和 DSH 网络转发。

#### U4 首次/救砖 UART 烧录

U4 不能通过 P4 的 USB 或 SDIO 烧录，必须准备 **3.3 V 电平 USB-TTL 编程器**（CH340C、CP2102 等），接 U4 UART0 的 TX、RX、GND（TX/RX 交叉，GND 共地，不要用编程器向整板反灌 3.3 V）。

当前验证板操作步骤：

1. 整机断电。
2. 短接 **R44**（IO2/DAT0 下拉）、**R8**（GPIO0/BOOT 下拉）、**R6**（手动使能 CHIP_PU/EN）三个焊盘。
3. 保持短接给整机上电，在 ESP-IDF 命令行执行 `idf.py -p COMx flash monitor`；这里的 `COMx` 是 USB-TTL 编程器端口，不是 P4 的 USB 口。
4. 烧录完成后先断电，取下三处短接，再重新上电。

复刻板必须提供等效的 IO2 下拉、GPIO0 下拉、CHIP_PU 手动使能测试点或跳线，并引出 U4 UART0 TX/RX/GND；`CHIP_PU` 只能复位，不能替代 UART 下载；烧录时不要让 P4 驱动 GPIO14/GPIO54。短接前确认位号，不要把电源或 3.3 V 短接到地。

#### U4 eFuse（一次性，不可逆）

4-bit SDIO 需要 DAT2/GPIO12 上拉，但复位时 GPIO12 是 MTDI strap；高电平会选 1.8 V Flash，而 U4WDH 是 **3.3 V Flash**。推荐永久烧写 eFuse 固定 3.3 V 供电：

```bat
:: 在 ESP-IDF 命令行环境执行；COMx 改为 U4 串口
espefuse.py -p COMx --chip esp32 summary
espefuse.py -p COMx --chip esp32 set_flash_voltage 3.3V
espefuse.py -p COMx --chip esp32 summary
```

确认 summary 出现：

```text
Flash voltage (VDD_SDIO) set to 3.3V by efuse
```

并确认 `XPD_SDIO_FORCE=1`、`XPD_SDIO_REG=1`、`XPD_SDIO_TIEH=1`。烧写前确认芯片是 ESP32-U4WDH（3.3 V Flash）；eFuse 烧写中断可能永久损坏芯片。新版 esptool 5.x 命令为 `espefuse set-flash-voltage`，IDF 5.5.4 的 esptool v4.12 使用下划线。

**IO2/DAT0 上拉会阻止 U4 进入 UART 下载模式**（下载要求复位时 GPIO0=0 且 GPIO2=0），所以每次刷 U4 都要按上面的 R44/R8/R6 短接流程进入下载；eFuse 只解决 Flash 电压选择。不要在没有确认的情况下拆除 IO12/DAT2 上拉。如果不想烧 eFuse，只能自行改用 1-bit SDIO/SPI 并修改固件，不属于默认支持路径。

### 7.3 SD 卡 OTA

- 把 `Hei_Mao_Pod-Host.bin` 和/或 `Hei_Mao_Pod-Copr.bin` 放入 SD 卡 `HEI_MAO_POD_SYS/BIN/`。
- 开机时扫描一次；只有版本严格更高才弹窗提示。确认后先更新 U4（如需要），再更新 P4；U4 失败不会提交 P4。
- U4 更新必须在蓝牙和 Wi-Fi 都关闭时进行；U4 没有 factory 分区，两个 OTA 槽都损坏只能 UART 恢复。
- P4 每个 OTA 槽为 3.4375 MiB，P4 app 不能超过该大小；U4 每个 OTA 槽为 1.75 MiB。OTA 分区必须位于 16 MiB 以下，不支持 bootloader/分区表 OTA。
- P4 OTA 成功后通过 PMIC 整机重启；新镜像首次启动失败会由 bootloader 回滚。
- 首次启用 OTA、换新工程名或分区表变化时必须 USB 完整烧录一次；P4 OTA 后如果再用 USB 烧录，先擦除 `otadata` 区域 `0x810000/0x2000`，否则可能仍从 OTA 槽启动。
- 第一个支持 SDIO OTA 的 U4 固件必须先用 UART 烧录一次；支持 Wi-Fi 的 U4 固件需要包含 Wi-Fi 命令/事件（当前 1.2.2）。

---

## 8. DSH 插件与本地语音服务部署

### 8.1 DSH 插件（`dsh-device-bridge/`）

- 当前插件版本 `0.10.0`，纯 Node.js ESM，无 npm 依赖、无需构建；在 DSH Desktop 插件管理里添加 `dsh-device-bridge` 目录的绝对路径并重启 DSH。
- 插件针对 DSH Desktop `0.2.2-rc.1`（Host API `0.2.x`）编写；DSH 升级后需要重新确认接口兼容性。
- 插件提供左侧“设备控制台”和本机管理页，可搜索/配对/解除配对，以及“测试按键”模拟一轮不消耗 token 的会话；详细安装、配对、协议和测试说明见 `dsh-device-bridge/README.md`。
- 设备与电脑需在同一局域网，允许 UDP `47320`（发现）和 TCP `47321`（数据）；如果无法广播发现，可在控制台按 IP 搜索。设备仅在 DSH 监控模式前台、亮屏未锁屏且 Wi-Fi 已连接时启用网络。
- 环境变量：`DSH_DEVICE_BRIDGE_DISCOVERY_PORT`（默认 47320）、`DSH_DEVICE_BRIDGE_ADMIN_PORT`（默认 47322）、`DSH_DEVICE_BRIDGE_DATA_DIR`、`DSH_DEVICE_BRIDGE_PC_NAME`、`DSH_DEVICE_BRIDGE_WHISPER_DIR`（语音 sidecar 目录）。
- 明文协议提醒：配对 token 只用于免重复确认，不是加密边界；审批/问答、语音 WAV、识别文字和 prompt 均明文传输，只用于可信局域网。

### 8.2 本地 faster-whisper sidecar

语音输入由电脑本机识别（sidecar 监听 `127.0.0.1:9000`），音频不会上传外网。仓库在 [`dsh-whisper/`](dsh-whisper/) 提供服务端脚本和 `requirements.txt`；模型权重和 Python 虚拟环境需在本地准备。未配置 sidecar 时，DSH 监控、审批等功能仍可正常使用。

#### 8.2.1 安装与模型

需要 Windows 10/11 64 位和 Python 3.11 64 位；GPU 模式还需要 NVIDIA 显卡驱动。没有 NVIDIA GPU 可使用 CPU 模式（见下），但加载和识别明显更慢。模型约 1.6 GB，`venv` 约 2 GB，建议预留至少 6 GB 空间；默认模型在 CUDA float16 下约需 2.6 GB 显存，建议至少 4 GB 显存。

1. 安装 [Python 3.11](https://www.python.org/downloads/windows/)（安装时勾选 **Add python.exe to PATH**）；GPU 模式再安装 [NVIDIA 显卡驱动](https://www.nvidia.cn/geforce/drivers/)。不需要单独安装完整 CUDA Toolkit。
2. 准备 sidecar 目录并安装依赖。示例使用 `D:\HeiMaoPodWhisper`：

   ```powershell
   Copy-Item -Recurse "<仓库目录>\dsh-whisper" "D:\HeiMaoPodWhisper"
   cd D:\HeiMaoPodWhisper
   py -3.11 -m venv venv   # 没有 py 启动器时，改用 Python 3.11 的 python.exe 完整路径
   venv\Scripts\python.exe -m pip install -r requirements.txt
   ```

   也可以直接使用仓库中的 `dsh-whisper/`，其 `.gitignore` 已忽略 `venv/`、`models/`、`logs/`、`tmp/` 和缓存目录。`requirements.txt` 固定了实测的 faster-whisper、CTranslate2、FastAPI 和 CUDA 运行库版本。虚拟环境绑定本机路径，不要跨机器复制。

   没有 NVIDIA GPU 时，编辑 `start-whisper.ps1`，把 `WHISPER_DEVICE` 改为 `cpu`、`WHISPER_COMPUTE_TYPE` 改为 `int8`。

3. 下载模型 `mobiuslabsgmbh/faster-whisper-large-v3-turbo` 的全部文件到 `D:\HeiMaoPodWhisper\models\faster-whisper-large-v3-turbo\`。目录中应包含 `model.bin`（约 1.6 GB）、`config.json`、`configuration.json`、`preprocessor_config.json`、`tokenizer.json`、`vocabulary.json`。

   - ModelScope：<https://www.modelscope.cn/models/mobiuslabsgmbh/faster-whisper-large-v3-turbo>（国内推荐）。也可以安装 CLI 后下载：

     ```powershell
     venv\Scripts\python.exe -m pip install modelscope
     venv\Scripts\modelscope.exe download --model mobiuslabsgmbh/faster-whisper-large-v3-turbo --local_dir D:\HeiMaoPodWhisper\models\faster-whisper-large-v3-turbo
     ```
   - Hugging Face：<https://huggingface.co/mobiuslabsgmbh/faster-whisper-large-v3-turbo/tree/main>；国内可用镜像 <https://hf-mirror.com/mobiuslabsgmbh/faster-whisper-large-v3-turbo/tree/main>。

   模型目录不完整时 sidecar 会启动失败，不要只下载配置文件。让 faster-whisper 按模型名自动下载也可行，但首次启动依赖网络、耗时不可控，容易超过插件超时，不作为推荐方式。

#### 8.2.2 接入 DSH 插件

请显式设置 `DSH_DEVICE_BRIDGE_WHISPER_DIR` 指向实际 sidecar 目录，不要依赖插件内置默认值：

```powershell
# 仅当前终端有效；需从该终端启动 DSH Desktop
$env:DSH_DEVICE_BRIDGE_WHISPER_DIR = "D:\HeiMaoPodWhisper"

# 或持久化到当前用户环境变量，重新启动 DSH Desktop 后生效
setx DSH_DEVICE_BRIDGE_WHISPER_DIR "D:\HeiMaoPodWhisper"
```

该目录必须包含 `start-whisper.ps1`、`stop-whisper.ps1`、`whisper_server.py`、`venv\` 和 `models\`。

插件行为：

- 插件加载时不启动 sidecar。收到完整语音并需要识别时才访问 `127.0.0.1:9000/health`；没有服务才调用 `start-whisper.ps1`。
- 插件启动前已经存在且健康的手动实例会被复用，插件退出时不会停止它；插件只停止自己启动的 sidecar。没有 Windows 服务或开机自启；DSH 异常崩溃留下的 sidecar 可用 `stop-whisper.ps1` 手动停止。
- 语音上传完成后，插件最多等待约 27 秒，设备端等待 30 秒。首次冷启动可能超时，加载完成后重试即可；也可以先手动运行一次 `start-whisper.ps1`。
- 默认启用 CUDA float16、中文、Silero VAD 过滤静音和内置简体中文标点提示词；`start-whisper.ps1` 会写入模型、设备、精度、VAD 等默认环境变量，修改这些设置需要编辑脚本。`WHISPER_PROMPT` 可在启动前设置，设为 `off` 关闭提示词。
- 设备上的识别结果需用户确认后才会作为 prompt 发给当前 DSH 会话。
- sidecar 自己的 `logs\whisper-server.log` 会记录识别文本，按敏感数据保管；插件日志不输出完整识别文本。

#### 8.2.3 手动验证

```powershell
# 后台启动并等待 /health 就绪
powershell -NoProfile -ExecutionPolicy Bypass -File D:\HeiMaoPodWhisper\start-whisper.ps1 -WaitSeconds 90

# 前台运行，便于查看加载或识别错误
powershell -NoProfile -ExecutionPolicy Bypass -File D:\HeiMaoPodWhisper\start-whisper.ps1 -Foreground

# 检查健康状态
Invoke-RestMethod http://127.0.0.1:9000/health

# 用任意 16 kHz 单声道 WAV 测试识别（设备实际发送的是 μ-law WAV）
curl.exe -s -X POST "http://127.0.0.1:9000/v1/audio/transcriptions" `
  -F "file=@D:\HeiMaoPodWhisper\test.wav;type=audio/wav" `
  -F "language=zh" -F "response_format=json"

# 停止
powershell -NoProfile -ExecutionPolicy Bypass -File D:\HeiMaoPodWhisper\stop-whisper.ps1
```

#### 8.2.4 常见问题

- **`/health` 打不开**：用 `-Foreground` 运行并查看 `logs\whisper-server.log`；确认路径正确、`venv\Scripts\python.exe` 可运行、9000 端口未被占用。
- **CUDA/DLL 错误（`cublas64_12.dll`、`cudnn64_9.dll` 等）**：确认 NVIDIA 驱动和 `requirements.txt` 中的 CUDA wheel 已安装；临时可改用 CPU 模式验证。
- **模型加载失败/`model.bin` 找不到**：确认模型目录直接包含 `model.bin`，文件未下载不完整；按 8.2.1 重新下载完整模型。
- **设备提示语音识别超时**：多为首次冷启动；先手动运行 `start-whisper.ps1` 并等 `/health` 返回 `ok` 后再使用。CPU 模式更慢。
- **设备提示“没有识别到语音”**：默认 Silero VAD 会过滤纯静音；确认麦克风模块、音量和说话距离。不要直接关闭 VAD，否则空录音可能重新产生“字幕志愿者/感谢观看”等幻觉。
- **标点缺失或简繁混杂**：默认提示词已偏向简体中文和标点，但短句不保证；可通过 `WHISPER_PROMPT` 调整。
- **插件退出后 sidecar 仍在运行**：多见于 DSH 异常崩溃；下次插件会把健康实例当作外部实例继续使用，需要时手动运行 `stop-whisper.ps1`。

---

## 9. 复刻检查清单

1. **硬件版本**：当前固件要求 P4 输出 MCLK 到 CS43131 XTI（GPIO46 经 3.3 V→1.8 V 电平转换），DAC 侧不含有源晶振；旧板 DAC master 方案不适用。
2. **U4 烧录/eFuse**：PCB 必须引出 U4 UART0 TX/RX/GND，并提供 IO2 下拉、GPIO0 下拉、CHIP_PU 手动使能测试点；4-bit SDIO 按第 7.2 节烧写 3.3 V Flash eFuse（一次性不可逆）。
3. **SDIO 上拉**：4-bit SDIO 的 CLK/CMD/DAT0–3 需要 10–90 kΩ 上拉；P4 的 SDMMC slot1 通过 GPIO matrix 使用 GPIO14–19，SD 卡 slot0 使用固定引脚和 GPIO45。
4. **扩展模块插座**：IO27~IO31 在摄像头模块和组合音频模块间复用，只能二选一；IO28 用于开机识别（音频模块上拉、摄像头模块下拉），IO27/IO29 在摄像头模块下必须保持硬件上拉并与 P4 断开；详见第 3 章。
5. **I2C 总线**：I2C0（触摸 CST820、DA7280）与 I2C1（PMIC、CS43131、RTC、BMI270、摄像头 SCCB/VCM）不要混用；两组都有上拉和总线电容要求，新增器件后需验证连续触摸/震动稳定性。
6. **USB 与 I2S**：P4 USB 使用芯片专用 USB_DM/USB_DP 焊盘，不是 GPIO49/50；CS43131 I2S 使用 GPIO46/49/50/51，不要接错。
7. **电源**：AXP2101 DCDC4 供 DAC 1.8 V，ALDO3 供 U4 3.3 V；DCDC1 是系统 3.3 V 主供电，由硬件/eFuse 常开，固件不动 DCDC1；充电默认上限 500 mA，USB 声卡模式降到 100 mA；线性充电器实际电流受输入限流和温度调节影响。
8. **显示屏**：CO5300 MIPI-DSI，DPI 16 MHz / lane 320 Mbps 已验证；480 Mbps 会导致重启，不要未经测试提高。
9. **字体**：`font/` 是当前中文界面字库；自定义歌名/书名缺字时需用 LVGL 字体工具重新生成并更新字体分区，不能依赖内置 Montserrat 显示中文。
10. **SD 卡**：必须 FAT32，32/64 KiB 簇，不支持 exFAT；仓库不包含 PCB/原理图/外壳/认证文件，以上引脚来自固件配置，不替代完整电气设计。

---

## 10. 已知限制与常见问题

### 10.1 已知限制

- 视频只支持 460×460 裸 MJPEG，不支持 MP4/H.264/HEVC；图片只支持 baseline JPEG；电子书只支持 UTF-8 TXT。
- FLAC 最高 24-bit/96 kHz；WAV 最高 32-bit/192 kHz（176.4 kHz 未单独验证）；不支持静默重采样、float/ADPCM/A-law 等格式。
- 组合音频模块的扬声器路由最高 96 kHz；176.4/192 kHz WAV 需使用 CS43131 耳机路由（见第 3.3 节）。
- 蓝牙与 Wi-Fi 只能二选一；Wi-Fi 仅 2.4 GHz 开放/WPA/WPA2；蓝牙 A2DP 延迟较高，不建议用于视频同步监听。
- USB 声卡固定 96 kHz/24-bit、无麦克风；不支持 192 kHz。
- 扩展模块二选一且只能在开机识别，不支持热插拔：摄像头模块仅支持 OV5647 + DW9714P 单张拍照和点击对焦，不支持录像、变焦、闪光灯（见第 3.2 节）；旧独立扬声器/麦克风模块不再支持，需使用 MAX98357A + SPK0838 组合音频模块（见第 3.3 节）。
- DSH 大文本/发送步骤时锁屏再打开，仍偶发内存压力、Wi-Fi 断开或 SD 卡掉线的问题正在继续排查（已有一些缓解）。
- 本项目不是消费级认证成品；P4 MCLK 相噪/抖动、量产 EMC、176.4 kHz 等未完成正式测量。

### 10.2 常见问题

- **SD 卡无法挂载**：格式化为 FAT32（32/64 KiB 簇）；exFAT 不支持；换一张已知正常的卡排除老化/供电问题。
- **视频没画面/没声音/拖动不同步**：检查 `MEDIA/video/视频名_<fps>fps/` 文件夹和 `.mjpeg` 同名、帧率标记；音轨必须同名 PCM WAV；重新导出视频后重新生成 `.vix`。
- **音乐不显示或不播放**：检查 `MUSIC/<文件夹>/` 结构和音频扩展名；FLAC/WAV 超限或编码不支持时会拒绝播放；封面/歌词缺失不影响歌曲。
- **扩展模块不识别/没有摄像头、扬声器或麦克风**：模块只在开机识别一次，需插好后重启；组合模块和摄像头模块不能同时插入；确认 IO28 识别电平（组合音频模块上拉为高，摄像头模块下拉为低），详见第 3.1 节。
- **蓝牙找不到/连上又断开**：确认 U4 已完整烧录当前固件，检查 CHIP_PU/SDIO 上拉；换一个音箱交叉验证是否是耳机自身 wear/multipoint 行为。
- **Wi-Fi 搜索不到或连不上**：确认 U4 是支持 Wi-Fi 的固件且蓝牙已关闭；仅支持 2.4 GHz 开放/WPA/WPA2，不支持 WPA3-only、企业认证和 5 GHz；检查路由器 AP 隔离。
- **DSH 连不上/不弹配对**：确认设备在 DSH 模式前台、亮屏未锁屏且 Wi-Fi 已获得 IP；确认电脑防火墙允许 UDP 47320/TCP 47321；配对请求需在 60 秒内于设备弹窗确认。
- **DSH 语音输入异常**：先检查 `http://127.0.0.1:9000/health` 和 sidecar 日志，详细排查见第 8.2.4 节。
- **OTA 没有提示**：固件的 bin 文件名需正确且版本号必须严格高于当前版本；U4 更新前关闭蓝牙和 Wi-Fi；首次启用 OTA 或换工程名需先 USB 完整烧录。

---

## 11. 第三方组件与许可

本项目使用/整合了 ESP-IDF、LVGL、`esp_audio_codec`、minimp3、`usb_device_uac`、`esp_serial_slave_link`、Bosch BMI270 SensorAPI、Source Han Sans/Montserrat 字体、Python/Tkinter 以及可选的 PyInstaller（仅打包）等第三方组件。本地语音识别 sidecar 源码位于 `dsh-whisper/`，使用 faster-whisper、CTranslate2、FastAPI/Uvicorn、NVIDIA CUDA 运行库和 Whisper 模型；模型权重与依赖运行库不随仓库分发。各组件和字体保留其原始许可证与版权声明；复制、分发或商业使用前请逐一核对对应目录中的 LICENSE/版权文件。PC 媒体转换工具不打包 FFmpeg，用户需自行安装并遵守所用 FFmpeg 构建的许可证。

本仓库当前未附带统一的 P4/U4 项目许可证文件；对外发布前请由项目维护者补充明确的开源许可证。
