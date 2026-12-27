# Hei Mao Pod

Hei Mao Pod 是一台基于 **ESP32-P4** 的 460×460 便携多媒体播放器，带本地音乐、视频、图片、电子书、时钟/番茄钟/闹钟、拍照、锁屏动画、自定义壁纸、触觉反馈、USB 声卡、蓝牙音频输出、Wi-Fi 联网和 DSH 监控/语音输入。

本仓库包含 P4 主固件、ESP32-U4WDH 蓝牙/Wi-Fi 协处理器固件、DSH 设备桥接插件（`dsh-device-bridge/`）、PC 媒体转换工具（`HEI_MAO_POD_TOOL`）、媒体索引工具和主机回归测试。**不包含 PCB、原理图、外壳或物料清单**；硬件复刻请根据下面引脚表自行设计和核对。DSH 语音识别使用的本地 faster-whisper sidecar 不随仓库分发，当前开发机部署在 `F:\PROJECT\HEI_MAO_POD_2\dsh-whisper`。

> **当前硬件版本说明**
>
> 当前 `main` 固件使用 **P4 I2S master / CS43131 slave**：DAC 侧已移除 24.576 MHz 有源晶振，P4 从 **GPIO46** 输出 22.5792/24.576 MHz MCLK，经电平转换接送 CS43131 XTI。使用旧版“DAC 为 I2S master”的 PCB 时，本固件不适用，需要恢复旧的 DAC master 代码和晶振。
>
> 新方案已通过 4–5 小时连续播放和 2026-11-26 新板测试；P4 MCLK 相噪/抖动、正式量产板长期稳定性和 176.4 kHz 仍待单独验证。

## 1. 功能概览

- 本地音乐：MP3、FLAC、PCM WAV；文件夹即歌曲，支持封面和 LRC。
- 视频：460×460 裸 MJPEG，可选同步 WAV 音轨和可拖动定位的 `.vix` 索引。
- 图片：460×460 JPEG 浏览、缩略图、全屏查看和壁纸选择；同时支持相机目录的原生尺寸照片（如 1920×1080）等比缩放显示。
- 电子书：UTF-8 TXT、可选封面、阅读进度保存。
- 时钟：番茄钟（拖动环形刻度盘选择时长，倒计时结束显示通知并震动）和闹钟（5 个按星期重复的 RTC 闹钟，可编辑开关/时间/星期，响铃时通知栏显示并提供停止）。
- 拍照：OV5647 实时预览（460×460）、单张 1920×1080 JPEG 拍照保存到 `MEDIA/cam`；支持点击自动对焦（DW9714P VCM）；不支持录像和机内麦克风录音。可选的 SPK0838HT4H-1 PDM 麦克风模块只用于 DSH 语音输入，不用于相机录音保存。
- 触觉反馈：DA7280 驱动。默认编译配置为装壳后谐振约 137 Hz 的新款 LRA（`LRA-137Hz-8ohm`，固定 137 Hz + 显式反相刹车尾）；旧款 NFP-ELV081530（176 Hz）参数保留为编译期选项 `HAPTIC_MOTOR_SELECT=0`。支持按钮按下/松开、开关两段式、滚轮/滑条/键盘棘轮、通知一长一短、计时/闹钟两短一长、开关机 500 ms 长震动以及充放电 800 ms 扫频，详见 6.3 节。
- 锁屏：MJPEG 动画、时间/日期/星期、电源键和触摸唤醒。
- 蓝牙：U4 协处理器提供 Classic BT A2DP Source；可转发音乐和视频音轨的 PCM，但 A2DP 约 150–300 ms 延迟，视频实际使用建议保持本机 DAC；空闲无 PCM 约 5 秒后暂停 A2DP 媒体流以降低功耗；与 Wi-Fi 互斥。
- 无线网络：U4 协处理器提供 2.4 GHz Wi-Fi STA；设置页短按开关、长按进入配网页，支持开放/WPA/WPA2、扫描选网、明文密码键盘、保存最近一个成功连接的网络并自动重连；上电默认关闭，与蓝牙互斥，不支持 WPA3-only/Enterprise。状态栏 Wi-Fi 图标只在已连接并获得 IP 后显示。
- USB：P4 原生 USB HS UAC2 声卡，固定 96 kHz/24-bit 立体声、无麦克风。
- DSH 监控：进入“DSH 监控”模式、Wi-Fi 已连接且屏幕点亮未锁屏时，U4 响应 UDP 47320 发现并监听 TCP 47321，P4 按协议 v5 与电脑端 `dsh-device-bridge/` 插件通信。页面显示当前聚焦的 DSH 根会话最新一轮转录（用户消息气泡、步骤/耗时、编辑/写入增删行数、完整最终回答分页），支持权限审批（允许一次/拒绝）、普通选项问答、停止本轮、配对确认/远程解除配对；任务结束播放一轮“两短一长”震动提醒。详见 5.5 节。
- 语音输入（DSH 监控）：插入 SPK0838HT4H-1 PDM 麦克风扩展模块并在开机识别后可用。空闲时右侧圆键显示话筒图标，点击进入语音输入：按住录音、松开识别，识别文字自动追加到已有草稿末尾并带闪烁光标，可逐字退格/发送；关闭输入模式保留草稿，发送成功才清空。录音最长 15 秒、最短 300 毫秒，设备编码为 16 kHz 单声道 8-bit μ-law WAV 上传给电脑插件，由本机 faster-whisper sidecar 识别；用户确认后作为普通 prompt 提交给当前聚焦、空闲的 DSH 根会话。详见 5.6 节。
- 设置：无线网络、蓝牙、姿态感应/计步、RTC 时钟、锁屏和壁纸、固件版本。
- OTA：从 SD 卡 `BIN` 目录更新 P4 和 U4；不支持 bootloader/分区表 OTA。

## 2. 硬件概览

### 2.1 主要器件

| 项目 | 型号/配置 |
|---|---|
| 主控 | ESP32-P4，32 MB PSRAM，32 MB Flash |
| 显示 | CO5300 MIPI-DSI，460×460，RGB565；TE = GPIO23 |
| 触摸 | CST820 电容触摸，I2C0 |
| 摄像头 | OV5647 MIPI CSI 2-lane 模块，板载 25 MHz 晶振；对焦 VCM 为 DW9714P（I2C1） |
| 麦克风模块（可选） | SPK0838HT4H-1 PDM 数字 MEMS，扩展模块插座；DATA=GPIO30，CLK=GPIO31，SELECT 模块内接地，IO28 检测上拉 |
| 扬声器模块（可选） | MAX98357A I2S 功放，扩展模块插座；IO27=DIN，IO28=BCLK，IO29=LRCLK，IO30=SD_MODE，IO31 检测上拉；最高 96 kHz |
| 触觉 | DA7280 LRA 驱动（I2C0，0x4A）+ 默认 137 Hz 新款 X 轴 LRA（装壳后实测谐振约 137 Hz；旧款 NFP-ELV081530/176 Hz 参数保留为编译开关） |
| 电源管理 | AXP2101，I2C1 |
| DAC | CS43131，I2S slave，外部 24.576 MHz 由 P4 GPIO46 提供 |
| 蓝牙/Wi-Fi 协处理器 | ESP32-U4WDH，4 MB Flash，SDIO slave；Classic BT A2DP Source + Wi-Fi STA + DSH 网络转发 |
| RTC | PCF85063TP，I2C1 |
| IMU | BMI270，I2C1 |
| 环境光 | ALS-PT19-315C/L177/TR8，GPIO22 |
| 存储 | microSD，FAT32，建议 32/64 KiB 簇 |
| USB | P4 原生 USB HS，专用 USB_DM/USB_DP 焊盘 |

### 2.2 固件使用的引脚

| 功能 | 引脚/说明 |
|---|---|
| 触摸 I2C0 | SDA=GPIO7，SCL=GPIO8，RST=GPIO5，INT=GPIO6 |
| 触觉 DA7280 | I2C0（与触摸共用 SDA=GPIO7、SCL=GPIO8）；7-bit 地址 0x4A；nIRQ 未使用 |
| 摄像头 OV5647 | 开机检测 GPIO28（模块 10 kΩ 下拉，P4 内部上拉，低电平=存在）；SCCB 走 I2C1，7-bit 地址 0x36；MIPI CSI 2-lane 差分直连；模块板载 25 MHz XCLK |
| 麦克风模块 SPK0838HT4H-1 | 开机检测 GPIO28（模块外部上拉，P4 内部下拉，高电平=存在）；DATA=GPIO30，CLK=GPIO31，SELECT 模块内接地；PDM RX 使用 I2S0（16 kHz 单声道 16-bit） |
| 扬声器模块 MAX98357A | 开机检测 GPIO31（模块外部上拉，P4 内部下拉，高电平=存在）；DIN=GPIO27，BCLK=GPIO28，LRCLK=GPIO29，SD_MODE=GPIO30 |
| 对焦 VCM DW9714P | I2C1，7-bit 地址 0x0C（备选 0x18）；XSD 接 OV5647 GPIO0 |
| PMIC AXP2101 | I2C1：SDA=GPIO48，SCL=GPIO47；IRQ=GPIO10；7-bit 地址 0x34 |
| DAC CS43131 | I2C1：SDA=GPIO48，SCL=GPIO47；BCLK=GPIO51，LRCK/WS=GPIO50，SDIN=GPIO49；MCLK=GPIO46；RESET=GPIO52，INT=GPIO53 |
| U4 SDIO | P4 CLK=GPIO18，CMD=GPIO19，D0=GPIO14，D1=GPIO15，D2=GPIO16，D3=GPIO17 |
| U4 CHIP_PU | P4 GPIO54 |
| RTC PCF85063TP | I2C1，INT=GPIO11，7-bit 地址 0x51 |
| BMI270 | I2C1，INT1=GPIO12，7-bit 地址 0x68（CSB 高、SDO 低） |
| 环境光 | GPIO22 / ADC1_CH6 |
| 音量键 | 上=GPIO35，下=GPIO34，低有效 |
| SD 检测 | GPIO45 |
| MIPI DSI PHY | 内部 LDO_VO3，2.5 V；DPI 16 MHz、lane 320 Mbps |

> 注意：P4 的 **USB HS 使用芯片专用 USB_DM/USB_DP 焊盘**，与 GPIO49/50 的 I2S 信号不是同一组焊盘，不要混淆。
>
> CS43131 的 MCLK/BCLK/WS/DOUT 都要经过 3.3 V→1.8 V 电平转换；DAC 侧不要再保留 24.576 MHz 有源晶振。
>
> 摄像头模块的 **IO27（CLK）与 IO29（GPIO1/使能）已由硬件上拉并与 P4 断开**，固件完全不配置/不驱动这两个脚；不要恢复对它们的 GPIO 操作。
>
> 扩展模块插座 **IO27~IO31** 在扬声器、麦克风、摄像头模块间复用，同一时间只能插入一个模块，固件只在开机识别一次（不支持运行中热插拔）：扬声器模块由 IO31 外部上拉识别，麦克风模块由 IO28 外部上拉识别，摄像头模块由 IO28 外部下拉识别。麦克风模块占用 **IO30（DATA）和 IO31（CLK）**，不是永久空闲引脚；插入麦克风时音频播放 TX 会固定使用 I2S1，把 I2S0 让给 PDM RX。

### 2.3 电源与复刻风险

- AXP2101 为 PMIC；DCDC4 给 DAC 供 1.8 V，ALDO3 给 U4 供 3.3 V。实板测量 U4 蓝牙峰值电流约 100 mA，长时间蓝牙播放测试正常。
- DA7280 触觉驱动由系统 3.3 V（AXP2101 DCDC1）常供电；DCDC1 是系统主供电，已由硬件/eFuse 设定为使能并输出 3.3 V，固件不重复配置、不修改 PMIC 的 DCDC1。
- 充电默认上限 800 mA；AXP2101 是线性充电器，实际电流受输入限流、VINDPM、电池温度和 die 温度热调节影响。
- PMIC 的 10 秒 PWRON 硬件强制关断是软件崩溃时的最后保护；软件 6 秒提示、10 秒强制策略不要随意改动。

## 3. SD 卡与目录

使用 **FAT32**（不支持 exFAT），建议 32/64 KiB 簇。FAT32 单文件上限 4 GiB−1。

```text
SD 卡根目录/
└── HEI_MAO_POD_SYS/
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
    │   ├── cam/                  # 相机照片（拍照自动保存 IMG_*.jpg）与图片浏览
    │   ├── pictures/             # 其他图片/壁纸候选
    │   ├── video/
    │   │   └── 视频名_24fps/
    │   │       ├── 视频名_24fps.mjpeg
    │   │       ├── 视频名_24fps.wav
    │   │       └── 视频名_24fps.vix
    │   └── lock_scr/000.mjpeg    # 可选锁屏动画
    ├── BIN/                      # P4/U4 OTA bin
    └── .hmcache/                 # 自动生成的曲库/视频索引，可删除
```

- 启动时会自动创建缺失的系统目录；`.hmcache` 是可丢弃缓存，不要手工编辑。
- 文件名建议使用 UTF-8；文件名/目录名有字节上限，过长会被跳过或报错，不会静默截断。

## 4. 媒体准备

### 4.1 音乐

每个一级文件夹代表一首歌，文件夹名就是界面标题，**不递归扫描**。

- 音频扩展名：`.mp3`、`.flac`、`.wav`；
- 一个文件夹内只选一个音频；误放多个时按文件名字节序取第一个；
- 封面 `.jpg` 和歌词 `.lrc` 必须与音频文件同主名；
- 封面要求 **240×240、普通 baseline JPEG、最大 256 KiB**；
- LRC 要求 UTF-8（可带 BOM、CRLF、`offset`、多时间标签），最大 256 KiB；
- 缺封面/歌词不影响播放。

格式限制：

| 格式 | 支持范围 |
|---|---|
| MP3 | 32/44.1/48 kHz，16-bit，单/双声道 |
| FLAC | 最高 **24-bit / 96 kHz**；更高 FLAC 会在打开解码器前拒绝 |
| WAV | PCM format 1 / WAVE_FORMAT_EXTENSIBLE，16/24/32-bit，单/双声道，32/44.1/48/88.2/96/176.4/192 kHz |

- 176.4 kHz 尚未单独实板验证；
- WAV 不支持 float32、ADPCM、A-law/μ-law、8-bit、多声道；
- 不支持 DSD/DoP、AAC、APE 等；
- 不做静默重采样或截断；不支持的格式会停止播放并打印串口原因。

封面可用 ffmpeg 从任意图片生成：

```bash
ffmpeg -i cover_input.jpg -vf "scale=240:240:force_original_aspect_ratio=decrease,pad=240:240:(ow-iw)/2:(oh-ih)/2:black" -q:v 2 song.jpg
```

### 4.2 图片与壁纸

图片查看器首页有两个入口卡片：

- “相机” → `MEDIA/cam`：拍照模式保存的照片（`IMG_YYYYMMDD_HHMMSS.jpg`，RTC 无效时为 `IMG_BOOT_*.jpg`，同秒重名自动追加 `_1`、`_2`…），也用于浏览已有图片；拍照保存后下次进入图片模式会自动重扫该目录；
- “其他图片” → `MEDIA/pictures`：普通图片和壁纸候选。

要求：

- 扩展名 `.jpg` / `.jpeg`；
- 普通 8-bit baseline JPEG，不支持 PNG、HEIC、progressive JPEG；
- 单张最大 **2 MiB**；
- 每个目录最多索引 **4096** 个文件；只扫描该层，不递归子目录；
- 460×460 JPEG 走直接解码快路径；其他尺寸（单边 ≤2048，最大约 1920×1080 原生缓冲）先按原生尺寸解码，再等比装入 460×460 全屏显示并留黑边，缩略图中心裁切填满；相机照片为 1920×1080，可直接全屏查看；
- 尺寸超出原生解码上限或格式错误会在界面提示失败，不会用占位图冒充原图。

壁纸仍要求 **460×460** JPEG。壁纸设置在“设置 → 锁屏和壁纸 → 壁纸设置”中完成，选择范围同样是 `MEDIA/pictures`；壁纸保存到 Flash 后，没插 SD 卡也会保留。普通 460×460 图片可用 ffmpeg 统一缩放并补黑边：

```bash
ffmpeg -i input.jpg -vf "scale=460:460:force_original_aspect_ratio=decrease,pad=460:460:(ow-iw)/2:(oh-ih)/2:black" -q:v 2 output.jpg
```

### 4.3 电子书

```text
BOOKS/
└── 书名/
    ├── book.txt       # UTF-8，最大 8 MiB
    └── cover.jpg      # 可选
```

- 文件夹名就是书名；
- 每本书一个 `.txt`，UTF-8（支持 BOM、CRLF/CR）；不支持 GBK/GB18030、EPUB、PDF；
- 正文最大 8 MiB，最多索引 128 本书；
- 封面要求普通 baseline JPEG，最大 512 KiB，主图不超过 **320×480**；推荐 **280×400**；
- 封面缺失或格式不支持不影响 TXT 阅读，只显示占位图；
- 阅读进度按书名、TXT 大小/修改时间和排版版本保存，换书或修改正文后会从第一页开始。

### 4.4 视频

视频是裸 MJPEG，不是 MP4/H.264。一个视频一个文件夹，文件夹名必须带帧率标记。

```text
MEDIA/video/
└── 秒速五厘米_24fps/
    ├── 秒速五厘米_24fps.mjpeg
    ├── 秒速五厘米_24fps.wav    # 可选
    └── 秒速五厘米_24fps.vix    # 可选，精确拖动
```

规则：

- 文件夹名和视频文件名必须一致；`24fps`、`30fps`、`60fps` 标记决定播放节奏；
- 视频：460×460、8-bit、三段 baseline JPEG 连续拼接的 `.mjpeg`/`.mjpg`，单文件 <4 GiB；
- 音频：可选同名 `.wav`，只支持普通 PCM format 1、16/24/32-bit、单/双声道；
- 不支持 `WAVE_FORMAT_EXTENSIBLE` 视频音轨、float WAV、AAC/MP3 视频音轨；
- 旧式 `MEDIA/video/xxx.mjpeg` 平铺文件仍可播放，但没有音轨和索引，拖动只能按文件比例估算。

#### 当前已验证的制作流程（24fps 示例）

以下流程是基于 ffmpeg 的当前做法。**第 3 步必须使用第 2 步生成的缩放/补边中间文件**，否则缩放和补边不会进入最终 MJPEG。

```powershell
# 1. 分离音频为 48 kHz/16-bit/立体声 WAV
ffmpeg -i "原视频名.mp4" -vn -acodec pcm_s16le -ar 48000 -ac 2 "原视频名_24fps.wav"

# 2. 缩放到 460x460 并补黑边（中间 MP4，仅用于下一步）
ffmpeg -i "原视频名.mp4" -vf "scale=460:460:force_original_aspect_ratio=decrease,pad=460:460:(ow-iw)/2:(oh-ih)/2:black" -r 24 -c:a copy "原视频名_24fps.mp4"

# 3. 从中间文件转成裸 MJPEG（无音轨）
ffmpeg -i "原视频名_24fps.mp4" -r 24 -q:v 1 -an "原视频名_24fps.mjpeg"

# 4. 生成可选拖动索引（脚本路径相对项目根目录；也可改用绝对路径）
python scripts\mjpeg_index.py "完整路径\原视频名_24fps.mjpeg"
```

`mjpeg_index.py` 本身不依赖当前目录：它只读取传入的 MJPEG、在视频同目录写出 `.vix`，并调用 `PATH` 中的 `ffprobe`。上面的命令写 `scripts\...`，只是因为脚本位于项目根目录；如果在媒体文件夹执行，把脚本路径换成项目根的绝对路径即可，不需要先 `cd` 到项目根。

然后建立同名文件夹，把 `.mjpeg`、`.wav`、`.vix` 放进去：

```text
MEDIA/video/原视频名_24fps/
```

说明：

- 第二步的中间 MP4 不需要放进 SD 卡；
- 音轨必须来自同一源、同一时间段；源音频不建议多声道；
- `-r 24` 必须和文件名里的 `24fps` 一致；
- MJPEG 编码器默认 baseline；不要用 progressive JPEG；
- 如果源视频没有音轨，跳过第 1 步，播放时静音；
- 重新导出视频后应重新生成 `.vix`；索引和文件大小不匹配时固件会自动忽略索引并回退到按文件比例估算。

#### 为什么要 `.vix`

裸 MJPEG 没有逐帧时间戳，而且通常是变码率。没有索引时，拖动进度条只能按文件大小比例估算视频位置，而音频按时间定位，拖动后可能音画不同步。`.vix` 是 PC 端用 ffprobe 生成的稀疏“时间→帧→字节偏移”表，1 小时 24fps 约 15 KB；有索引时拖动误差约不超过 1 帧。连续播放始终以音频实际播放时间为准，不依赖索引。

索引工具支持：

```text
--fps 24/30/60       文件名没有帧率标记时手动指定
--interval 0.5       检查点间隔，越小拖动越精确、索引越大
--ffprobe PATH        ffprobe 不在 PATH 时指定
```

### 4.5 锁屏动画

可选文件：

```text
MEDIA/lock_scr/000.mjpeg
```

要求：460×460、8-bit、三段 baseline JPEG、444/422/420 采样，按 60fps 播放，整个文件不超过 4 MiB。固件启动时把它导入 Flash 的双槽存储，之后即使没有 SD 卡也会使用已验证的 Flash 副本。

替换动画：替换 SD 卡中的 `000.mjpeg` 后重启；没有运行时热插拔更新。不要在没有备份/可恢复固件的情况下随意做 Flash 断电测试。

## 5. 操作

### 5.1 主界面手势

- 屏幕左边缘向右滑：打开模式切换栏（音乐/视频/图片/电子书/USB 声卡/时钟/DSH 监控/拍照；拍照入口只在开机检测到摄像头模块时显示，模式栏可上下滚动）；
- 屏幕右边缘向左滑：打开声光调节栏（亮度、音量、静音、自动亮度）；
- 状态栏区域向下滑：打开设置；
- 音乐页非边缘上滑：展开歌曲列表；列表上边缘下滑收起；
- 音乐页左右滑：上一首/下一首；点击封面切换封面/歌词；
- 时钟页左右滑：在番茄钟（默认页）和闹钟页之间切换；
- 锁屏页上滑：解锁；
- 设置页从底部上滑：收起设置；
- 视频、图片、电子书全屏页保留各自的返回/左右切换/翻页手势。

### 5.2 电源、锁屏和按键

- 电源键短按：亮屏时进入锁屏；暗屏时唤醒；
- 锁屏空闲 10 秒：亮度渐变到 0 并进入 Light-sleep（不播放时）；
- 触摸、电源键、已启用的抬手唤醒可恢复锁屏；
- 长按电源键约 6 秒：显示关机/重启/取消提示；
- 持续按住约 10 秒：AXP2101 硬件强制断电，即使软件无响应；
- 音量上/下 GPIO35/34：短按 ±5，长按约 400 ms 后每 100 ms 重复；
- 暗屏时仅在有音频活动且系统电源未处理关机时允许音量键调整（不点亮屏幕、不打开音量面板）；
- 触觉反馈（按钮/开关/棘轮/通知/计时/开关机/充放电）见 6.3 节，实体音量键本身不产生震动。

### 5.3 设置页

设置网格包含：

- 无线网络：短按切换 Wi-Fi 开关（开启时自动关闭蓝牙，二者互斥）；长按进入 Wi-Fi 子页，可扫描 2.4 GHz 热点、选择网络、在明文密码弹窗中通过底部动画键盘输入密码、查看已保存网络；长按已保存网络卡片可确认取消保存。只保存最近一次成功连接（DHCP 获得 IP）的 SSID 和明文密码；Wi-Fi 密码与蓝牙配对信息均保存在 NVS；仅支持开放/WPA/WPA2，不支持 WPA3-only 或企业认证；
- 蓝牙：短按开关；长按进入蓝牙子页（扫描/连接/配对记忆/取消配对）；开启时自动关闭 Wi-Fi；
- 姿态感应：计步、抬手唤醒开关；开关意图写入 NVS，步数和温度不持久化；
- 时钟：设置 RTC 时间、日期、星期；
- 锁屏和壁纸：防误触开关、壁纸设置入口、锁屏设置占位；
- 设置标题右侧显示 P4/U4 固件版本 `V<p4>(<u4>)`。

USB 声卡、时钟、DSH 监控和拍照入口在左侧模式栏，不在设置网格；拍照入口只在开机检测到 OV5647 模块时显示。

### 5.4 拍照模式

- 拍照入口只在开机时检测到 OV5647 后出现，不支持运行中热插拔；开机未接模块或检测失败时需关机接好后重启；
- 预览为 460×460 实时画面（传感器 RAW8 800×800 → CSI/ISP → PPA 缩放）；进入拍照页会暂停本地音乐并释放解码器，退出后恢复（系统关机流程除外）；
- 底部白色圆环/实心圆按钮是触摸快门，功能与拍照页下的 GPIO35（音量+）等价；GPIO34（音量-）在拍照页无动作；
- 点击画面（小位移点击）执行 DW9714P 自动对焦：对焦框白色表示对焦中，绿色表示成功，红色表示失败；对焦期间预览继续刷新；对焦/拍照在途时连击会被忽略；
- 按快门后暂停预览，切换到 OV5647 RAW10 1920×1080，取图并用 P4 硬件 JPEG（质量 85）保存为 `MEDIA/cam/` 下的 `IMG_YYYYMMDD_HHMMSS.jpg`，随后恢复预览并提示“已保存/保存失败”；照片为整幅 1920×1080，不裁成方形；
- 锁屏会停止 CSI/PPA 与预览以释放硬件资源，解锁回到拍照页后重新启动预览；
- 当前不录像，也不保存麦克风录音；SPK0838HT4H-1 PDM 麦克风模块只用于 DSH 语音输入。没有变焦、闪光灯或手动曝光 UI。

### 5.5 DSH 监控模式

“DSH 监控”是模式切换栏中的内置模式，用于在局域网内远程查看和操作 DSH 当前聚焦的根会话。

**工作条件与网络行为**

- 只有在 **DSH 监控模式位于前台、屏幕点亮且未锁屏、Wi-Fi 已连接并获得 IP** 时，设备才启用网络：U4 响应 UDP `47320` 发现查询并监听 TCP `47321`，P4 只通过 `bt_link` 的 DSH 转发通道收发原始 TCP 字节；
- 锁屏、熄屏、打开设置/电源弹窗、离开 DSH 模式或 Wi-Fi 断开时，设备关闭连接和监听；条件恢复后重新监听，等待电脑插件用已保存 token 自动重连；配对 token 保留在 NVS（`player` 命名空间的 `dshpair` key），不因锁屏/退出模式删除；
- 配对只能由电脑发起：设备弹窗显示电脑名称和来源 IP，用户确认后保存 token；也支持电脑远程 `unpair` 解除配对；设备不主动连接电脑；
- **明文安全提醒**：当前 DSH 设备链路是明文 TCP/UDP，不提供 TLS、证书、加密或完整性校验；配对 token 只用于免重复确认，不是安全边界。任何能访问设备 `47320/47321` 的局域网设备都可以尝试连接或嗅探，审批/问答答案、语音 WAV、识别文字和 prompt 也会以明文传输。只应在受信任的家庭局域网使用，**不要把 47321 端口转发到公网**。

**页面显示与操作**

- 顶部显示会话标题、总体状态和本轮用时；中部为可分页滚动的转录区：用户消息以右侧圆角气泡显示，步骤行显示状态/步骤名/耗时，编辑或写入步骤可附加 `+N/-N` 行数统计，任务完成后在同一滚动区显示完整最终回答；设备本地最多缓存两页，滚动到边界时通过 `page_request` 向电脑请求相邻页；
- 右侧圆形按钮在任务运行（`running`）时从右侧滑入显示停止键，空闲时向右滑出；点击停止发送 `stop` 并等待电脑 `ack`，运行状态变化由电脑通过 `update`/`reset` 下发；
- 权限审批弹窗来自电脑 `open_approval`，提供“允许一次/拒绝”；普通选项问答弹窗只在设备握手声明 `user-question-options` 能力时由电脑下发，答案通过 `question_answer` 回传；审批/选项问答弹窗显示时播放一长一短 `HAPTIC_EVENT_NOTIFY`，任务结束播放一轮“两短一长”提醒；
- 设备不保存会话内容、审批文本或完整转录到 Flash；切换/锁屏后旧页面内容由下一次电脑连接重新下发。

**电脑端插件（`dsh-device-bridge/`）**

- 本仓库包含“DSH Device Bridge”插件（当前 `0.10.0`，无 npm 依赖、无需构建），协议版本仍为 v5（握手协议字符串 `dsh-device-bridge/5`，帧格式为 4 字节大端 JSON 长度 + UTF-8 JSON，单帧最大 8192 字节）；
- 插件作为 DSH Host + Client 组合插件安装在 DSH Desktop 中（针对 DSH Desktop `0.2.2-rc.1` / Host API `0.2.x` 编写），跟踪 DSH 主视图当前聚焦的根会话，把最新一轮转录分页发给设备；安装/配置/控制台与协议细节见 `dsh-device-bridge/README.md`；
- 插件提供 DSH 左侧“设备控制台”原生面板和备用本机管理页（默认只监听 `127.0.0.1` 随机端口，管理页 URL 写入数据目录 `admin-url.txt`）；控制台支持搜索、配对、解除配对以及“测试按键”模拟一轮不消耗 token 的会话（测试画面保留到停止测试或设备断开）；
- 环境变量：`DSH_DEVICE_BRIDGE_DISCOVERY_PORT`（默认 47320）、`DSH_DEVICE_BRIDGE_ADMIN_PORT`（默认 47322）、`DSH_DEVICE_BRIDGE_DATA_DIR`、`DSH_DEVICE_BRIDGE_PC_NAME`；语音 sidecar 路径可用 `DSH_DEVICE_BRIDGE_WHISPER_DIR` 覆盖（默认见 5.6 节）。

### 5.6 语音输入（DSH 监控）

**设备端交互**

- 需要插入 SPK0838HT4H-1 PDM 麦克风扩展模块并在开机时被识别；模块只在开机识别一次，不支持运行中热插拔。未检测到麦克风时不声明 `voice-input` 能力，DSH 空闲状态不显示话筒键；
- 设备已连接电脑、当前模式空闲（`runState=idle`）时，右侧圆键滑入并显示话筒图标；点击进入语音输入模式：主键动画移动到屏幕下方居中，屏幕中心展开输入框（392×150），输入框左侧出现退格键、右侧出现发送键；
- **按住麦克风键录音，松开结束并上传识别**；录音最短 300 ms（不足提示“说话时间太短”），最长 15 s（到时自动结束）；
- 输入框使用带闪烁光标的 `lv_textarea`（2px 白色竖线、500 ms 明灭，始终位于文字末尾）；一次识别完成后文字**自动追加**到已有草稿末尾，不覆盖前一段；支持中文/英文字符级退格；
- 点击输入框外空白区域关闭语音输入模式：收起输入框，主键动画回到右侧原位置，**已输入草稿保留**；再次点击话筒键会恢复草稿、光标位置在末尾。锁屏、离开 DSH 模式、打开审批/问答弹窗或任务开始运行导致收起时同样保留草稿；只有在发送成功后草稿才清空；
- 点击发送且电脑返回 `prompt_result ok:true` 后关闭语音模式并清空草稿；失败时保留全部文字并在输入框底部显示中文错误（例如无活动会话、agent 运行中、审批挂起、sidecar 不可用或发送超时）；
- 任务运行（`running`）时话筒键向右滑出，在屏幕外切换为停止图标后再向左滑回原位；任务结束回到空闲后按相同两段动画切回话筒；
- 输入草稿上限 1024 UTF-8 字节，超出部分按 UTF-8 字符边界截断，不会产生半个汉字。

**设备端与电脑端协议（DSH v5 可选扩展）**

- 设备在成功 `pair_result`/`auth_result` 的 `features` 数组中声明 `"voice-input"`（仅检测到麦克风时）；
- 录音在设备本地由独立 PSRAM 栈 worker（`dsh_voice`）采集：I2S0 PDM RX 得到 16 kHz 单声道 16-bit PCM，每 20 ms 一块即时编码为 G.711 μ-law 8-bit，并加标准 44 字节 RIFF/WAVE 头（format tag 7）。因此上传格式为 `wav_mulaw`、`sampleRate=16000`、`channels=1`、`bits=8`；最大 240000 字节 μ-law 数据（15 s ≈ 240044 字节 WAV）；
- 设备按协议 v5 JSON 帧分块上传：`voice_begin`（`id`/`format`/`sampleRate`/`channels`/`bits`/`durationMs`/`bytes`（含 WAV 头）/`chunks`）→ 若干 `voice_chunk`（`seq` 从 0 递增，`data` 为每块独立标准 Base64，每块最多 5376 原始字节、7168 字符）→ `voice_end`（`chunks`/`bytes`）。插件按 `seq` 独立解码并拼接完整 WAV 后交给 sidecar；
- 电脑返回 `voice_result`：成功 `{"v":5,"type":"voice_result","id":"voice-N","ok":true,"text":"..."}`，失败带 `ok:false`、`code`、`message`；`text` 必须非空、合法 UTF-8 且 ≤1024 字节；
- 用户点击发送后设备发 `{"v":5,"type":"prompt","id":"prompt-N","text":"..."}`，插件校验后将文本作为**普通用户消息**通过 DSH Host 的 `sessionController.prompt`（`mode: "queue"`）提交给当前聚焦、空闲的根会话，不修改系统提示、不执行命令、不切换会话；入队后立即返回 `prompt_result`（`ok:true` 或带 `code`/`message` 的失败）。设备等待 `prompt_result` 超时 10 秒，等待识别结果超时 30 秒。

**电脑端 faster-whisper sidecar**

- 设备只负责采集和上传；识别由电脑端本地 HTTP sidecar 完成，不占用 P4 内部 RAM/Flash，也不需要联网。当前开发机部署目录为 `F:\PROJECT\HEI_MAO_POD_2\dsh-whisper`（默认值，可用插件环境变量 `DSH_DEVICE_BRIDGE_WHISPER_DIR` 覆盖），**不包含在本仓库中**；
- 服务只监听回环地址 `127.0.0.1:9000`，基于 faster-whisper + CTranslate2，默认加载本地 `large-v3-turbo` 模型（约 1.6 GB）并使用 NVIDIA GPU CUDA `float16`（实测 RTX 5060 Ti 16GB 显存约 2.6 GB，5.8 秒中文音频识别约 0.23 秒；可在 sidecar 环境变量改为 CPU/`int8`，速度明显更慢）；
- 接口：`GET /health` 返回 `{"status":"ok","model":...,"device":...,"compute_type":...,"language":...}`；`POST /v1/audio/transcriptions` 接收 multipart/form-data，字段 `file`（WAV 文件）、`language=zh`、`response_format=json`，返回 `{"text":"识别出的文字"}`；
- 生命周期：sidecar **没有开机自启**。插件在第一次需要识别时按需启动 `start-whisper.ps1`（或直接拉起 `venv\Scripts\python.exe whisper_server.py`），等待 `/health` 就绪；DSH 插件退出时只停止由自己启动的实例，不误杀用户手动启动的服务。也可手动执行 `start-whisper.ps1`/`stop-whisper.ps1`，日志在 `dsh-whisper\logs\whisper-server.log`；
- sidecar 不可用、启动失败或识别失败时，插件回 `voice_result ok:false`，设备输入框保留草稿并显示中文错误提示；不会崩溃或阻塞 DSH/设备其他消息。

## 6. 蓝牙、Wi-Fi、USB 与触觉

### 6.1 蓝牙

蓝牙由 U4 协处理器执行，P4 负责 UI、音乐解码、PCM 重采样和 SDIO 通信。

- 蓝牙默认关闭，开机时 U4 由 P4 GPIO54 保持在复位；蓝牙与 Wi-Fi 互斥，开启 Wi-Fi 会自动关闭蓝牙；
- 打开蓝牙：P4 释放 U4、等待启动并握手、自动重连上次配对设备；
- 关闭蓝牙：先发送停止/断开命令，再关闭 SDIO 链路并把 U4 置回复位；ALDO3 不断电，配对信息保留；
- 音频空闲停流：连接后不主动启动 A2DP 媒体流，P4 收到真实 PCM 并积累到启动阈值后才发送 MEDIA_START；连续约 5 秒没有待发 PCM 时发送 MEDIA_STOP 暂停 AVDTP、保留 ACL，让 U4 的空闲策略降低功耗；下一次播放自动重新启动媒体流；
- 当前代码会把音乐和视频音轨的 PCM 都转发到蓝牙。A2DP 有约 150–300 ms 延迟，视频会出现口型不同步；视频场景建议不要让蓝牙连接，或接受延迟；
- USB 声卡会话明确设置 `no_bluetooth`，不会向蓝牙转发；
- 蓝牙连接时本机 DAC 静音，音量由 P4 PCM gain 控制；
- 扫描/连接/配对/AVRCP 音量等行为依赖 U4 固件，U4 必须运行本仓库的 `u4_a2dp` 组合固件；
- 如果 U4 无法启动/蓝牙异常，先检查 U4 是否完整 UART 烧录、CHIP_PU 和 SDIO 上拉，不要仅根据 P4 日志判断 SDIO 协议问题。

### 6.2 USB 声卡

- 左侧模式栏选择 USB 声卡；
- 固定 **96 kHz / 24-bit / 双声道**，无麦克风；
- P4 使用 USB HS 和内部 UTMI PHY；
- 主机要求 Windows 10 1703+ 或 Linux 原生 UAC2；Windows 7 不支持；
- 只有检测到 VBUS 且 USB 数据线连接后才尝试枚举；
- 进入模式会暂停本地音乐；开流初期会丢弃约 1 秒主机残留数据；
- 当前不支持 32-bit/192 kHz USB 音频，也不支持麦克风；
- 连接 PC 时充电电流会临时降低到约 300 mA，退出后恢复。

### 6.3 触觉反馈

- 硬件：DA7280（I2C0，7-bit 地址 0x4A）；VDD 由系统 3.3 V（DCDC1）常供。默认编译配置 `HAPTIC_MOTOR_SELECT=HAPTIC_MOTOR_LRA130_8OHM` 对应新款 130 Hz 级、8 Ω X 轴 LRA（装壳后实测谐振约 137 Hz）；旧款 NFP-ELV081530 的参数通过 `HAPTIC_MOTOR_SELECT=HAPTIC_MOTOR_NFP_ELV081530` 保留。DA7280 与 CST820 共用 I2C0（400 kHz），I2C 访问、波形上传和触发全部在独立 haptic worker 中完成，LVGL 回调/ISR/音频路径只做非阻塞队列投递。
- 波形：使用 DA7280 RTWM 波形内存（100 字节，掉电丢失，每次 P4 启动重新上传并回读校验）；诊断日志默认关闭，运行在 Embedded Mode。默认 `LRA-137Hz-8ohm` 参数为固定 137.01 Hz、NOMMAX=0x33（约 1.193 Vrms）、ABSMAX=0x48（约 1.685 Vp）、IMAX=0x1A（216 mA 峰值），关闭 Active Acceleration、Frequency Tracking 和 Rapid Stop，使用关闭 AA 的有符号 4-bit 幅度；短脉冲采用“快速上升 + 保持 + 显式反相刹车尾”，刹车方向与驱动相反。旧款配置保留 176 Hz / 0.936 Vrms / ABSMAX 0x38 / IMAX 0x16 的独立寄存器参数，切换型号不会改动另一套数据。
- 事件类型：
  - 按键类控件（`lv_button` 及用 `ui_haptic_button_mark()` 标记的自定义按钮，包括设置页圆按钮、模式栏按钮、声光栏自动亮度/静音按钮、相机快门、DSH 停止/麦克风主键）：按下较实脉冲 + 松开较轻脉冲；
  - 开关（蓝牙、Wi-Fi、计步、抬手亮屏、防误触）：与 120 ms 滑动动画同步的两段式震动；
  - 棘轮：时钟设置滚轮跨档、番茄钟刻度盘跨档、闹钟编辑滚轮、电子书阅读页翻页/书架跨过书本中点、声光控制栏亮度/音量滑条每跨 5 个数值、Wi-Fi 密码键盘按键按下触发一次轻短“咔哒”；时钟/电子书/滑条/刻度盘限制最短 30 ms 间隔；
  - 通知：通知栏首次展开以及 DSH 审批/选项问答弹窗显示时，播放一长一短两段震动（约 174 ms 长脉冲 + 间隔 + 20 ms 短脉冲）；
  - 计时/闹钟提醒：番茄钟与闹钟共用“两短一长”节拍；番茄钟 10 轮，闹钟 60 轮（约 47.6 秒），均可由通知栏“停止”立即停止；DSH 任务从运行变为空闲时播放 1 轮提醒；
  - 开机/关机/重启：500 ms 固定谐振频率连续长震动（DRO，开机平滑淡入-保持-淡出，关机淡入更快、尾部淡出更长）；开机在触控 I2C0 初始化后尽快触发，关机在 NVS 保存后、PMIC 断电前调用 `haptic_power_feedback()` 同步等待约 540 ms 确保播放完毕；
  - 充放电：非熄屏状态下检测到 VBUS 插入/移除时播放约 800 ms DRO 宽频扫频，充电为 84→232 Hz 渐强后淡出，放电为严格时间反演（232→84 Hz）。
- 不触发触觉的路径：列表/网格滚动、页面切换、环境光自动调亮度、程序化恢复/同步滑条、静音按钮、实体音量键调整音量。
- 开机未检测到 DA7280（I2C 失败等）时后台每 2 秒重试，不影响启动、UI 或音频；固件不操作 PMIC DCDC1。

### 6.4 无线网络（Wi-Fi）

- P4 没有 Wi-Fi 射频；Wi-Fi 由 U4 协处理器承担（`u4_a2dp/main/u4_wifi.c`），P4 通过现有 SDIO 链路发送开关、扫描、连接、忘记命令并接收状态/扫描结果/连接事件。U4 运行 `u4_a2dp` 组合固件（协议 v2，当前 1.2.0），旧 U4 固件不支持 Wi-Fi 命令。
- P4 侧应用层为 `main/wifi_audio.c`，与 `bt_audio` 对称；Wi-Fi 上电默认关闭，开关状态不持久化；只保存最近一次成功连接（U4 DHCP 成功上报 IP）的 SSID 和密码，写入既有 `player/settings` 设置的 TLV 字段（id 14）。打开 Wi-Fi 且 U4 链路就绪时自动连接已保存网络；在 Wi-Fi 子页长按已保存网络卡片并确认可清除保存，同时通知 U4 `WIFI_FORGET`。
- 仅支持 2.4 GHz 开放/WPA/WPA2 热点；U4 Wi-Fi 配置裁剪掉 SoftAP、WPA3-SAE、OWE、WPA3/企业认证、TLS 客户端等，WPA3-only 热点无法连接。最大发射功率限制在 10 dBm。
- 蓝牙与 Wi-Fi 在应用层强制互斥：开启 Wi-Fi 会关闭蓝牙（U4 停止蓝牙扫描/断开 A2DP），开启蓝牙会关闭 Wi-Fi。U4 的 CHIP_PU 和 SDIO 链路由 `bt_link` 统一管理：蓝牙或 Wi-Fi 任一开启即保持 U4 上电，二者全关后等待约 600 ms 再将 U4 置回复位。
- 状态栏 Wi-Fi 图标只在 P4 收到 U4 `WIFI_CONNECTED`（已获得 IP）后显示；扫描列表在进入 Wi-Fi 子页时自动开始扫描，离开子页或锁屏时停止扫描，已建立的连接保持。
- DSH 监控模式依赖 Wi-Fi 已连接并获得 IP；U4 固件 OTA 在蓝牙或 Wi-Fi 任一开启时会被拒绝（见 7.4 节）。

## 7. 构建与烧录

### 7.1 P4 主固件

要求：

- ESP-IDF **v5.5.4**（工程依赖该版本的 I2S/JPEG/DPI 行为和生成补丁）；
- ESP32-P4 最小芯片修订 **3.0**；
- 32 MB Flash，32 MB PSRAM。

```bash
idf.py set-target esp32p4
idf.py build
idf.py -p COMx flash monitor
```

输出：

```text
build/Hei_Mao_Pod-Host.bin
```

- 首次烧录或分区表变化时必须执行完整 `idf.py flash`（不要只 `app-flash`）；
- `scripts/display_sleep.cmake` / `scripts/jpeg_cleanup.cmake` 会生成 v5.5.4 的 DPI suspend/resume 和 JPEG 清理补丁；不要直接修改安装的 SDK 或 `managed_components`；
- P4 OTA 分区必须全部位于 16 MiB 以下；当前每个 OTA 槽 3.4375 MiB，app 不能超过该大小；
- `version.txt` 当前为 **1.3.2**。

### 7.2 U4 蓝牙/Wi-Fi 协处理器固件

```bash
cd u4_a2dp
idf.py set-target esp32
idf.py build
idf.py -p COMx flash monitor
```

输出：

```text
u4_a2dp/build/Hei_Mao_Pod-Copr.bin
```

U4 是 ESP32-U4WDH：4 MB 片内 3.3 V Flash，无 PSRAM，运行 Classic BT A2DP Source、Wi-Fi STA（`u4_wifi.c`）和 DSH 网络转发（`u4_dsh.c`）；P4 与 U4 的 SDIO 协议当前为 v2。当前 `u4_a2dp/version.txt` 为 **1.2.0**。

#### U4 首次/救砖 UART 烧录（硬件操作）

U4 不能通过 P4 的 SDIO 或 CHIP_PU 烧录；P4 的 USB 口也不连接 U4。必须额外准备 **3.3 V 电平的 USB-TTL 串口编程器**（CH340C、CP2102 等），连接 U4 UART0 的 TX、RX、GND：TX/RX 交叉，GND 共地，逻辑电平 3.3 V。编程器只提供串口，不要用它向整板反灌 3.3 V。

当前验证板进入 U4 下载模式的方法：

1. 整机断电。
2. 短接板上 **R44、R8、R6** 三个位置的焊盘：
   - **R44**：将 IO2/DAT0 下拉到 GND；
   - **R8**：将 GPIO0/BOOT 下拉到 GND；
   - **R6**：手动使能 U4 的 CHIP_PU/EN。
3. 保持短接，给整机上电；在 ESP-IDF 命令行执行 `idf.py -p COMx flash` 或 `idf.py -p COMx flash monitor`。`COMx` 是 USB-TTL 编程器的端口，不是 P4 的 USB 口。
4. 烧录完成后先断电，再取下 R44/R8/R6 三处短接，然后重新上电。

> R44/R8/R6 是当前验证板的位号。复刻板必须在 PCB 上提供等效的 **IO2 下拉、GPIO0 下拉、CHIP_PU 手动使能** 测试点或跳线，并把 U4 UART0 TX/RX/GND 引出；否则无法首次烧录或救砖。短接前确认位号，不要短接电源或 3.3 V 网络。

`CHIP_PU` 只负责复位，不能替代 UART 下载。eFuse 烧写也使用上面同一套下载模式入口；烧写过程中不要断电。

### 7.3 U4 一次性 eFuse（不可逆）

4-bit SDIO 需要 DAT2/GPIO12 上拉，但 ESP32 复位时 GPIO12 是 MTDI strap：高电平会选择 1.8 V Flash 供电，而 U4WDH 是 **3.3 V Flash**。推荐永久烧写 eFuse 固定 VDD_SDIO=3.3 V：

```bat
:: 在 ESP-IDF 命令行环境执行；COMx 改为 U4 的串口
espefuse.py -p COMx --chip esp32 summary
espefuse.py -p COMx --chip esp32 set_flash_voltage 3.3V
espefuse.py -p COMx --chip esp32 summary
```

验证 summary 最后出现：

```text
Flash voltage (VDD_SDIO) set to 3.3V by efuse
```

并确认 `XPD_SDIO_FORCE=1`、`XPD_SDIO_REG=1`、`XPD_SDIO_TIEH=1`。

**烧写前必须确认：**

- 芯片确实是 ESP32-U4WDH（3.3 V 片内 Flash），不是 1.8 V Flash 型号；
- 供电稳定、UART TX/RX/GND 可靠；
- eFuse 是一次性操作，烧写中断可能永久损坏芯片；
- **IO2/DAT0 的外部上拉会阻止 U4 进入 UART 下载模式**，因为 ROM 下载要求复位时 GPIO0=0 且 GPIO2=0；当前板按 7.2 节的 R44/R8/R6 短接法进入下载模式（R44 拉低 IO2、R8 拉低 GPIO0、R6 手动使能 CHIP_PU），并避免 P4 在烧录期间驱动 GPIO14/GPIO54；复刻板需提供等效测试点；
- IO12/DAT2 的上拉不需要拆除；烧写走 UART 下载，不访问 Flash，烧完后上拉正好用于 4-bit SDIO；
- CHIP_PU 只能复位，不能烧录；PCB 必须提供 U4 UART0 TX/RX/GND、GPIO0、GPIO2 和 CHIP_PU 的测试点/跳线，并准备 USB-TTL 编程器；
- 新版 esptool 5.x 使用连字符 `espefuse set-flash-voltage`；IDF 5.5.4 自带 esptool v4.12 使用下划线。

**每次给 U4 刷固件仍然需要 GPIO0=0、GPIO2=0 后复位**；当前板按 7.2 节的 R44/R8/R6 短接流程进入下载模式。eFuse 只解决 Flash 电压选择，不改变下载模式。正常 SDIO 启动时 GPIO2 是 don't-care，上拉可以保留。

如果完全不想烧 eFuse，只能改用 1-bit SDIO 或 SPI，并避免 DAT2 在复位时被上拉；这会改变 U4 固件和 P4 链路配置，不是本仓库默认路径。

### 7.4 P4/U4 OTA

- 把 P4 `Hei_Mao_Pod-Host.bin` 和/或 U4 `Hei_Mao_Pod-Copr.bin` 放入 SD 卡 `HEI_MAO_POD_SYS/BIN/`；
- 开机约 99% 扫描一次，只有版本严格高于当前版本才提示；
- 用户确认后先更新 U4（如需要），再更新 P4；U4 失败不会提交 P4；
- U4 更新仅在蓝牙和 Wi-Fi 都关闭时执行（`u4_ota_host` 会拒绝 `bt_audio_is_enabled()` 或 `wifi_audio_is_enabled()` 时的更新请求）；U4 没有 factory 分区，两个 OTA 槽都坏只能 UART 恢复；
- P4 OTA 成功后通过 PMIC 整机重启；新 P4 镜像首次启动成功后标记有效，首次启动失败由 bootloader 回滚；
- 不支持 bootloader/分区表 OTA；分区表变化必须 USB 完整重烧；
- 首次启用 OTA/新工程名时必须 USB 完整烧录一次；P4 OTA 后将 otadata 指向 ota_0，若之后用 USB 烧录 factory，需要先擦 otadata `0x810000/0x2000`，否则仍可能启动 OTA 槽；
- U4 第一个支持 SDIO OTA 的固件必须先用 UART 烧录一次（旧固件只支持 UART）；支持 Wi-Fi 的 U4 固件需要包含 `WIFI_ENABLE/SCAN/CONNECT/FORGET` 命令与事件（当前 1.2.0）。

### 7.5 DSH 插件与本地语音识别 sidecar

- 电脑端 DSH 插件位于仓库 `dsh-device-bridge/`（当前 `0.10.0`，Node.js ESM，无 npm 依赖、无构建步骤）；在 DSH Desktop 插件管理器中添加该目录的绝对路径并重启 DSH。安装、插件配置、设备控制台和协议细节见 `dsh-device-bridge/README.md`；
- 插件针对 DSH Desktop `0.2.2-rc.1`（DSH Host API `0.2.x`）编写；DSH 升级后需要重新确认 `agents`、`session/event`、`approval/request`、`user-questions/request` 与 `sessionController.prompt` 接口兼容性；
- 本地语音 sidecar 不在本仓库内，当前部署在 `F:\PROJECT\HEI_MAO_POD_2\dsh-whisper`，由独立 Python 3.11 venv、`whisper_server.py`、`start-whisper.ps1`、`stop-whisper.ps1` 和本地 `faster-whisper-large-v3-turbo` 模型组成；依赖 faster-whisper/CTranslate2 及 NVIDIA CUDA 运行库（cuBLAS/cuDNN）位于该目录 venv 内，不依赖系统级 CUDA Toolkit；
- 手动启动/停止（PowerShell）：

  ```powershell
  powershell -NoProfile -ExecutionPolicy Bypass -File F:\PROJECT\HEI_MAO_POD_2\dsh-whisper\start-whisper.ps1
  powershell -NoProfile -ExecutionPolicy Bypass -File F:\PROJECT\HEI_MAO_POD_2\dsh-whisper\stop-whisper.ps1
  ```

  服务只监听 `127.0.0.1:9000`，日志在 `dsh-whisper\logs\whisper-server.log`（包含加载/预热/识别耗时）；`GET /health` 返回服务状态。插件默认在第一次语音识别时惰性启动它，并在 DSH 插件退出时停止自己启动的实例；没有 Windows 开机自启动项。
- GPU 运行库已安装到 sidecar 的 venv；若需回退 CPU，可修改 `start-whisper.ps1` 中的 `WHISPER_DEVICE`/`WHISPER_COMPUTE_TYPE`（或直接带着对应环境变量运行 `whisper_server.py`），识别耗时会明显增加。模型路径、语言、beam size、VAD、最大上传等参数见 `whisper_server.py` 与 `start-whisper.ps1`。

## 8. 复刻注意事项

1. **先确认硬件版本**：当前固件假设 DAC 侧没有有源晶振、P4 GPIO46 输出 MCLK、CS43131 ASP 为 slave。旧板 DAC master 方案需要旧代码/旧晶振，不能直接烧当前 main。
2. **P4 MCLK 电平/走线**：GPIO46 是 3.3 V，DAC XTI 是 1.8 V；必须电平转换，走线短、包地、串联 22–33 Ω。飞线仅用于验证，不应作为量产时钟布线。
3. **U4 eFuse/烧录**：按第 7.2/7.3 节处理 IO2、GPIO0、GPIO2、CHIP_PU、UART 和 USB-TTL 编程器；eFuse 不可逆。
4. **SDIO 上拉**：4-bit SDIO 要求 CLK/CMD/DAT0–3 有 10–90 kΩ 上拉；DAT2 上拉依赖 eFuse 固定 3.3 V。P4 SDMMC slot1 通过 GPIO matrix 使用 GPIO14–19；不要和 SD 卡 slot0 的固定 IOMUX 混淆。
5. **DAC/触摸/PMIC I2C 共用**：AXP2101、CS43131、RTC、BMI270、OV5647 SCCB 和 DW9714P VCM 共用 I2C1（GPIO48/47）；触摸 CST820 与 DA7280 共用 I2C0（GPIO7/8）；不要把两组总线混接。
6. **USB**：P4 USB HS 用专用 USB_DM/USB_DP 焊盘，不是 GPIO49/50；I2S 使用 GPIO49/50，二者不要接错。
7. **显示屏**：CO5300 MIPI-DSI，DPI 16 MHz / lane 320 Mbps；实测 lane 480 Mbps 会导致重启，不要未经测试提高。
8. **Flash/OTA**：P4 32 MB Flash；OTA app 必须 <16 MiB；U4 4 MB Flash；分区表/固定地址见 `partitions.csv` 和 `u4_a2dp/partitions.csv`。
9. **字体**：仓库的 `font/` 二进制包含工程当前字汇；自定义歌名/书名若出现缺字，需要按 LVGL 字体工具重新生成并更新字体分区，不能依赖内置 Montserrat 显示中文。
10. **硬件文件不在此仓库**：PCB、原理图、外壳、天线匹配和认证需自行完成；上面的引脚表来自固件配置，不是完整电气规范。
11. **摄像头模块**：OV5647 模块板载 25 MHz 晶振提供 XCLK；IO27（模块 CLK）和 IO29（模块 GPIO1/EN）由硬件上拉并与 P4 断开，固件不操作。IO28 检测脚要求模块侧 10 kΩ 下拉、P4 内部上拉（约 0.6 V）；不要加 4.7–10 kΩ 强外部上拉，否则分压进入不确定区。MIPI CSI 为 2-lane 差分直连；DW9714P 的 XSD 接 OV5647 GPIO0。IO30/31 在扬声器/麦克风模块下被复用，同一插座不能同时接入多个模块；见第 13 条。
12. **触觉供电与总线**：DA7280 挂在触摸 I2C0（400 kHz），与 CST820 共用总线和上拉，新增器件后需检查总线电容与连续触摸+震动压力下的稳定性；nIRQ 未使用，可悬空或仅留测试点。DA7280 由系统 3.3 V（DCDC1）常供；DCDC1 已由硬件/eFuse 配置为使能 3.3 V，固件不操作 PMIC DCDC1。默认固件按新款 137 Hz LRA 参数配置；若使用旧款 NFP-ELV081530 马达，需在编译时切换 `HAPTIC_MOTOR_SELECT=0` 后重新烧录。
13. **扩展模块插座（IO27~IO31）**：同一时间只能插入扬声器、麦克风、摄像头模块之一，固件只在开机识别一次，运行中插拔不会生效。麦克风模块 SPK0838HT4H-1：DATA=IO30、CLK=IO31、SELECT 模块内接地，IO28 模块外部上拉用于识别（P4 临时内部下拉读取高电平）；PDM RX 硬件只能使用 I2S0，因此检测到麦克风时音频播放 TX 固定改用 I2S1。扬声器模块 MAX98357A：DIN=IO27、BCLK=IO28、LRCLK=IO29、SD_MODE=IO30、IO31 外部上拉识别；扬声器路由最高支持 96 kHz，176.4/192 kHz WAV 会被明确拒绝。

## 9. 已知限制

- 视频只支持 460×460 裸 MJPEG，不支持 MP4/H.264/HEVC。
- 图片查看器支持 460×460 及原生尺寸（最大约 1920×1080）baseline JPEG，不支持 PNG/HEIC/progressive；壁纸仍必须 460×460。
- 电子书只支持 UTF-8 TXT，不支持 EPUB/PDF/GBK。
- FLAC 最高 24-bit/96 kHz；WAV 最高 32-bit/192 kHz；176.4 kHz 未单独验证。
- 音频播放不支持 float WAV、ADPCM、A-law/μ-law、8-bit、多声道、DSD/DoP；不支持静默重采样。16 kHz 单声道 8-bit μ-law WAV 只作为 DSH 语音输入在设备与电脑插件之间上传的中间格式，不用于本地音乐播放。
- 插入 MAX98357A 扬声器模块时本地扬声器路由最高只支持 96 kHz，176.4/192 kHz WAV 会被明确拒绝；没有扬声器模块且未接耳机时仍走 CS43131，可支持到 192 kHz。
- 蓝牙可转发音乐和视频音轨，但 A2DP 有 150–300 ms 延迟，视频口型会不同步；USB 声卡模式不转发蓝牙。
- 蓝牙与 Wi-Fi 互斥，不能同时开启；Wi-Fi 只支持 2.4 GHz 开放/WPA/WPA2，不支持 WPA3-only、企业认证、SoftAP 和 5 GHz；只保存最近一个成功连接的网络，Wi-Fi 开关状态不持久化。
- USB 声卡固定 96 kHz/24-bit、无麦克风、非 192 kHz。
- 拍照仅支持 OV5647 单张 1920×1080 JPEG 和 DW9714P 点击对焦；不支持录像、机内麦克风录音（SPK0838HT4H-1 仅用于 DSH 语音输入）、变焦、闪光灯和手动曝光；摄像头和麦克风模块都只在开机检测一次，不支持热插拔，且扩展模块插座同一时间只能插一个模块。
- DSH 监控依赖电脑端 DSH Desktop（针对 `0.2.2-rc.1`/Host API `0.2.x` 验证）、已安装的 `dsh-device-bridge` 插件和已连接 Wi-Fi；设备只显示插件当前聚焦的根会话，不支持设备端切换会话、编辑历史或发送自由文本（语音识别确认后的单句 prompt 除外）；DSH 链路为明文 TCP/UDP，没有 TLS/加密，只能用于受信任局域网。
- DSH 语音输入要求电脑本机运行 faster-whisper sidecar（回环 `127.0.0.1:9000`，默认需要支持 CUDA 的 NVIDIA GPU 才能获得流畅速度），设备端不内置 ASR；每次录音最长 15 秒、最短 300 毫秒，输入草稿上限 1024 UTF-8 字节；sidecar 模型、依赖和 GPU 显存不包含在仓库内。
- SD 卡只支持 FAT32，不支持 exFAT；单文件 4 GiB−1。
- P4 MCLK 相噪/抖动、量产板 EMC 和 176.4 kHz 性能没有完成正式测量。
- 本项目不是消费级成品；没有安全/医疗/车载等认证。

## 10. 常见问题

**视频列表没有视频**

- 检查 `MEDIA/video` 下的文件夹名是否包含 `24fps/30fps/60fps`；
- `.mjpeg/.mjpg` 是否与文件夹同名；
- 视频是否 460×460 baseline、文件是否 <4 GiB。

**视频没有声音**

- 是否有同名 `.wav`；
- WAV 是否为 PCM format 1、16/24/32-bit、单/双声道；
- 视频音轨不支持 `WAVE_FORMAT_EXTENSIBLE`；用 `ffprobe` 确认编码。

**拖动后音画不同步**

- 缺少 `.vix`，或视频重新导出后未重新生成索引；
- 索引与文件大小不匹配时会被自动忽略，回退到文件比例估算。

**图片不显示/提示尺寸错误**

- 使用 baseline JPEG，单张 ≤2 MiB；普通图片/壁纸推荐 460×460，原生尺寸图片最大约 1920×1080；
- 不要放 PNG/progressive JPEG；壁纸必须 460×460，其他尺寸先按 4.2 节转换。

**拍照入口不显示/相机不可用**

- 摄像头只在开机时检测一次，需接好模块后重启；运行中插拔不会出现入口；
- 检查 IO28 检测电平、I2C1 SCCB 地址 0x36、MIPI CSI 2-lane 连接，以及 IO27/IO29 已由硬件上拉并断开；
- 对焦红框/提示失败时检查 DW9714P VCM 是否在 I2C1 的 0x0C 或 0x18 响应；
- “保存失败”优先检查 SD 卡是否为 FAT32、剩余空间是否足够以及写入是否超时。

**音乐不显示**

- 检查 `MUSIC/<文件夹>/` 结构和 `.mp3/.flac/.wav` 扩展名；
- 检查 FLAC/WAV 是否超过格式上限；
- 封面/歌词缺失不会导致歌曲消失。

**SD 卡无法挂载**

- 格式化为 FAT32（exFAT 不支持）；
- 建议 32/64 KiB 簇；换一张已知正常的卡排除老化/供电问题。

**蓝牙找不到设备/连上又断开**

- 确认 U4 已完整 UART 烧录，不是旧/半写镜像；
- 检查 IO2 下载模式处理、CHIP_PU、SDIO 上拉和 U4 UART 烧录是否完整；
- 蓝牙可以转发音乐和视频音轨，但视频会因 A2DP 延迟而口型不同步；USB 声卡模式不转发蓝牙；
- 若只有某款耳机异常，可能是耳机 wear/multipoint/AVRCP 状态，换音箱交叉验证。

**USB 声卡没有声音**

- 使用能传数据的 USB 线，Windows 10 1703+；
- 设置里进入 USB 声卡模式，确认 VBUS 和主机枚举；
- 规格固定为 96 kHz/24-bit，不支持麦克风和 192 kHz。

**扩展模块不识别/DSH 没有麦克风键**

- 扩展模块只在开机时检测一次，插好后需重启；IO27~IO31 插座同一时间只能插扬声器、麦克风、摄像头模块之一；
- SPK0838HT4H-1 麦克风模块由 IO28 外部上拉识别，检查模块是否插紧、IO28 上拉是否正常，以及 IO30/IO31 是否被其他模块占用；
- 只有 DSH 监控模式位于前台、屏幕点亮未锁屏、Wi-Fi 已连接且任务空闲时才会显示话筒键；握手成功结果中需要包含 `voice-input` 能力，电脑端插件需为支持语音的版本（当前 0.10.0）。

**Wi-Fi 搜索不到网络/无法连接**

- 确认 U4 已刷入支持 Wi-Fi 的组合固件（当前 1.2.0）；Wi-Fi 与蓝牙互斥，先关闭蓝牙；
- 仅支持 2.4 GHz 开放/WPA/WPA2；WPA3-only、企业认证和 5 GHz 热点无法连接；
- 确认密码输入正确（输入栏明文显示）、路由器未开启 AP 隔离；长按已保存网络卡片可确认取消保存，再重新选择；设备只保存最近一次成功联网的网络；
- 状态栏 Wi-Fi 图标只在 U4 已连接并取得 IP 后显示。

**DSH 监控模式连不上电脑/不弹配对**

- 确认设备处于 DSH 监控模式前台、屏幕点亮未锁屏、Wi-Fi 已连接并获得 IP；锁屏、熄屏、退出模式或打开设置/电源弹窗会主动关闭监听和连接；
- 电脑与设备需在同一局域网且允许 UDP 47320 / TCP 47321；访客 Wi-Fi、AP 隔离或防火墙会阻断发现，可在插件控制台中使用“按 IP 搜索”；
- 确认 DSH 已安装 `dsh-device-bridge` 插件（当前 0.10.0）并重启；配对请求需在 60 秒内于设备弹窗确认；
- 当前 DSH 链路为明文局域网协议，不要把 47321 端口转发到公网。

**DSH 语音识别失败/发送失败**

- 检查麦克风模块是否在开机日志中被识别；录音不足 300 ms 会提示“说话时间太短”，超过 15 s 自动结束；
- 检查本机 `http://127.0.0.1:9000/health`、`dsh-whisper\logs\whisper-server.log`、本地模型目录以及 NVIDIA 驱动/显存；也可以手动执行 `start-whisper.ps1` 后重试；
- 发送失败时设备输入框会保留草稿并显示插件返回的中文原因：常见于没有聚焦的根会话、agent 正在运行、有审批/选项问答挂起、正在模拟测试或文本超过 1024 字节；
- sidecar 只监听本机回环地址，识别文字和 prompt 不会发送到外部服务；但语音、识别文字和 prompt 在设备到电脑之间仍是明文传输，只能在可信局域网内使用。

**固件版本显示 `V...(--)`**

- U4 版本未知或 U4 未运行；开启蓝牙或 Wi-Fi、完成 U4 握手后会更新；
- U4 固件太旧不支持 SDIO 查询时，只能先 UART 烧录。

## 11. PC 媒体转换工具（HEI_MAO_POD_TOOL）

`HEI_MAO_POD_TOOL/` 是一个运行在 Windows 上的媒体转换小工具，用于把 PC 上的视频、封面、图片和锁屏动画转换成项目要求的格式。详细说明、输出规则和开发/打包方式见 `HEI_MAO_POD_TOOL/README.md`。

### 11.1 依赖与环境

- **运行环境**：Windows 10/11 64 位；
- **必须由用户自行安装 FFmpeg**：本工具**不包含 `ffmpeg.exe` / `ffprobe.exe`**，使用前需要确保两个命令均可在命令行运行：

  ```text
  ffmpeg -version
  ffprobe -version
  ```

  可通过 `winget install Gyan.FFmpeg` 或从 FFmpeg 官网下载 Windows 构建并加入系统 `PATH`。安装或修改 `PATH` 后需要关闭并重新启动本工具。
- 工具按以下顺序查找 FFmpeg：环境变量 `HEIMAO_POD_FFMPEG_DIR` → 工具目录下的 `bin\` → 工具所在目录 → 系统 `PATH`。也可以直接把 `ffmpeg.exe`、`ffprobe.exe` 放到 `HEI_MAO_POD_TOOL\bin\`（该目录已被 `.gitignore` 忽略）。
- **使用已打包 exe 时无需安装 Python**：PyInstaller 单文件 exe 内已包含 Python 运行时和 Tkinter，只要求目标电脑安装 FFmpeg。
- 从源码运行需要 Python 3.10+（已在 3.11.15 验证）并带 Tkinter，无其他运行时 Python 第三方依赖；打包需要 PyInstaller（仅开发机需要）。

### 11.2 运行方式与打包

- 在仓库中进入工具目录并生成单文件 exe：

  ```powershell
  cd HEI_MAO_POD_TOOL
  .\build_exe.bat
  ```

  输出 `HEI_MAO_POD_TOOL\dist\HeiMaoPodVideoTool.exe`（约 10 MB）和 `dist\README.md`。该 exe 不包含 FFmpeg；分发时把这两个文件一起提供，并提醒用户自行安装 FFmpeg。`dist/`、`build/`、`.venv/` 等打包产物不在 Git 中提交。
- 从源码启动：

  ```powershell
  cd HEI_MAO_POD_TOOL
  .\.venv\Scripts\python.exe app.py
  ```

  首次使用源码运行前可按 `HEI_MAO_POD_TOOL/README.md` 创建 `.venv` 并安装 `requirements-build.txt` 中的 PyInstaller（仅在打包时需要；源码运行使用标准库 Tkinter）。

### 11.3 转换类型

界面顶部选择转换类型，五种模式均支持任意 FFmpeg 可解码的输入视频/图片：

| 类型 | 输入 | 输出/规则 |
|---|---|---|
| 视频转换 | 单个视频 | 可选标题和 24/30/60fps，选择输出目录，生成 `<标题>_<fps>fps/`：460×460 baseline MJPEG、源有音轨时的 48 kHz/16-bit/立体声 WAV、以及 `.vix` 索引 |
| 音乐封面 | 单张图片或文件夹（递归全部子文件夹） | 240×240 baseline JPEG，≤256 KiB；直接替换原图片：`.jpg` 原地覆盖，其他格式转为同名 `.jpg` 后删除原文件，同名 `.jpg` 已存在则跳过 |
| 电子书封面 | 单张图片或文件夹（递归全部子文件夹） | 280×400 baseline JPEG，≤512 KiB；直接替换原图片，替换规则同音乐封面 |
| 普通图片 | 单张图片或文件夹（递归全部子文件夹） | 460×460 baseline JPEG，≤2 MiB；默认居中裁剪填满，可选完整显示补黑边；“直接替换原图片”开关关闭时平铺输出到所选目录并保留原图（同名自动追加 `_1`、`_2`），开启时直接替换原图 |
| 锁屏动画 | 单个视频（仅单文件，时长 ≤4 秒） | 仅居中裁剪填满；460×460 baseline MJPEG、固定 60fps、最多 240 帧、≤4 MiB；初始质量 `-q:v 1`，超过 4 MiB 自动降低质量重试并弹窗提示，输出 `<输出目录>\000.mjpeg`；无音轨、无 `.vix`；复制到 `HEI_MAO_POD_SYS/MEDIA/lock_scr/000.mjpeg` 后重启设备生效 |

更多注意事项（临时文件、覆盖确认、锁屏动画 60fps 与电脑播放器显示时长的差异等）见 `HEI_MAO_POD_TOOL/README.md`。

## 12. 第三方组件与许可

本项目使用/整合了 ESP-IDF、LVGL、`esp_audio_codec`、minimp3、`usb_device_uac`、`esp_serial_slave_link`、Bosch BMI270 SensorAPI、Source Han Sans/Montserrat 字体、Python/Tkinter 以及可选的 PyInstaller（仅打包）等第三方组件。DSH 语音输入的本地 faster-whisper sidecar 使用 faster-whisper、CTranslate2、FastAPI/Uvicorn、NVIDIA CUDA 运行库和 Whisper 模型，均为可选外部部署，不包含在本仓库中。各组件和字体保留其原始许可证与版权声明；复制、分发或商业使用前请逐一核对对应目录中的 LICENSE/版权文件。PC 媒体转换工具不打包 FFmpeg，用户需自行安装并遵守所用 FFmpeg 构建的许可证。

本仓库当前未附带统一的 P4/U4 项目许可证文件；对外发布前请由项目维护者补充明确的开源许可证。
