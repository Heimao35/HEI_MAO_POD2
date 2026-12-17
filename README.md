# Hei Mao Pod

Hei Mao Pod 是一台基于 **ESP32-P4** 的 460×460 便携多媒体播放器，带本地音乐、视频、图片、电子书、拍照、锁屏动画、自定义壁纸、触觉反馈、USB 声卡和蓝牙音频输出。

本仓库包含 P4 主固件、ESP32-U4WDH 蓝牙协处理器固件、PC 媒体转换工具（`HEI_MAO_POD_TOOL`）、媒体索引工具和主机回归测试。**不包含 PCB、原理图、外壳或物料清单**；硬件复刻请根据下面引脚表自行设计和核对。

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
- 拍照：OV5647 实时预览（460×460）、单张 1920×1080 JPEG 拍照保存到 `MEDIA/cam`；支持点击自动对焦（DW9714P VCM）；不支持录像和麦克风录音。
- 触觉反馈：DA7280 驱动 NFP-ELV081530 LRA，支持按钮按下/松开、开关两段式、开机/关机长震动，以及时钟滚轮、电子书翻页/书架滚动、声光调节滑条棘轮。
- 锁屏：MJPEG 动画、时间/日期/星期、电源键和触摸唤醒。
- 蓝牙：U4 协处理器提供 Classic BT A2DP Source；可转发音乐和视频音轨的 PCM，但 A2DP 约 150–300 ms 延迟，视频实际使用建议保持本机 DAC；空闲无 PCM 约 5 秒后暂停 A2DP 媒体流以降低功耗。
- USB：P4 原生 USB HS UAC2 声卡，固定 96 kHz/24-bit 立体声、无麦克风。
- 设置：蓝牙、姿态感应/计步、RTC 时钟、锁屏和壁纸、固件版本。
- OTA：从 SD 卡 `BIN` 目录更新 P4 和 U4；不支持 bootloader/分区表 OTA。

## 2. 硬件概览

### 2.1 主要器件

| 项目 | 型号/配置 |
|---|---|
| 主控 | ESP32-P4，32 MB PSRAM，32 MB Flash |
| 显示 | CO5300 MIPI-DSI，460×460，RGB565；TE = GPIO23 |
| 触摸 | CST820 电容触摸，I2C0 |
| 摄像头 | OV5647 MIPI CSI 2-lane 模块，板载 25 MHz 晶振；对焦 VCM 为 DW9714P（I2C1） |
| 触觉 | DA7280 LRA 驱动（I2C0，0x4A）+ NFP-ELV081530 X 轴线性马达（170±8 Hz，实测谐振约 176 Hz） |
| 电源管理 | AXP2101，I2C1 |
| DAC | CS43131，I2S slave，外部 24.576 MHz 由 P4 GPIO46 提供 |
| 蓝牙协处理器 | ESP32-U4WDH，4 MB Flash，SDIO slave |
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
> 摄像头模块的 **IO27（CLK）与 IO29（GPIO1/使能）已由硬件上拉并与 P4 断开**，固件完全不配置/不驱动这两个脚；不要恢复对它们的 GPIO 操作。IO30/31 预留给 PDM 麦克风，当前固件未接入。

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

- 屏幕左边缘向右滑：打开模式切换栏（音乐/视频/图片/电子书/USB 声卡/拍照；拍照入口只在开机检测到摄像头模块时显示，模式栏可上下滚动）；
- 屏幕右边缘向左滑：打开声光调节栏（亮度、音量、静音、自动亮度）；
- 状态栏区域向下滑：打开设置；
- 音乐页非边缘上滑：展开歌曲列表；列表上边缘下滑收起；
- 音乐页左右滑：上一首/下一首；点击封面切换封面/歌词；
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
- 触觉反馈（按钮/开关/开关机/滚轮与滑条棘轮）见 6.3 节，实体音量键本身不产生震动。

### 5.3 设置页

设置网格包含：

- 无线网络：目前占位，未实现 Wi-Fi；
- 蓝牙：短按开关；长按进入蓝牙子页（扫描/连接/配对记忆/取消配对）；
- 姿态感应：计步、抬手唤醒开关；开关意图写入 NVS，步数和温度不持久化；
- 时钟：设置 RTC 时间、日期、星期；
- 锁屏和壁纸：防误触开关、壁纸选择、锁屏设置占位；
- 设置标题右侧显示 P4/U4 固件版本 `V<p4>(<u4>)`。

USB 声卡和拍照入口在左侧模式栏，不在设置网格；拍照入口只在开机检测到 OV5647 模块时显示。

### 5.4 拍照模式

- 拍照入口只在开机时检测到 OV5647 后出现，不支持运行中热插拔；开机未接模块或检测失败时需关机接好后重启；
- 预览为 460×460 实时画面（传感器 RAW8 800×800 → CSI/ISP → PPA 缩放）；进入拍照页会暂停本地音乐并释放解码器，退出后恢复（系统关机流程除外）；
- 底部白色圆环/实心圆按钮是触摸快门，功能与拍照页下的 GPIO35（音量+）等价；GPIO34（音量-）在拍照页无动作；
- 点击画面（小位移点击）执行 DW9714P 自动对焦：对焦框白色表示对焦中，绿色表示成功，红色表示失败；对焦期间预览继续刷新；对焦/拍照在途时连击会被忽略；
- 按快门后暂停预览，切换到 OV5647 RAW10 1920×1080，取图并用 P4 硬件 JPEG（质量 85）保存为 `MEDIA/cam/` 下的 `IMG_YYYYMMDD_HHMMSS.jpg`，随后恢复预览并提示“已保存/保存失败”；照片为整幅 1920×1080，不裁成方形；
- 锁屏会停止 CSI/PPA 与预览以释放硬件资源，解锁回到拍照页后重新启动预览；
- 当前不录像、不录音（IO30/31 的 PDM 麦克风未接入），也没有变焦、闪光灯或手动曝光 UI。

## 6. 蓝牙与 USB

### 6.1 蓝牙

蓝牙由 U4 协处理器执行，P4 负责 UI、音乐解码、PCM 重采样和 SDIO 通信。

- 蓝牙默认关闭，开机时 U4 由 P4 GPIO54 保持在复位；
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

- 硬件：DA7280（I2C0，7-bit 地址 0x4A）驱动 NFP-ELV081530 X 轴 LRA；VDD 由系统 3.3 V（DCDC1）常供。DA7280 与 CST820 共用 I2C0（400 kHz），I2C 访问和波形触发全部在独立 haptic worker 中完成，LVGL 回调/ISR/音频路径只做非阻塞队列投递。
- 波形：使用 DA7280 RTWM 波形内存（100 字节，掉电丢失，每次 P4 启动重新上传并回读校验）；驱动目标为实测谐振约 176 Hz、NOMMAX 0.936 Vrms、ABSMAX 0x38、IMAX 187.2 mA，启用频率跟踪、Active Acceleration 和 Rapid Stop。诊断日志默认关闭，运行在 Embedded Mode。
- 事件类型：
  - 按键类控件（`lv_button` 及用 `ui_haptic_button_mark()` 标记的自定义按钮，包括设置页圆按钮、模式栏按钮、声光栏自动亮度/静音按钮、相机快门）：按下较实脉冲 + 松开较轻脉冲；
  - 开关（蓝牙、计步、抬手亮屏、防误触）：与 120 ms 滑动动画同步的两段式震动；
  - 开机/关机/重启：约 207 ms 的三段渐强长震动；开机在触控 I2C0 初始化后尽快触发，关机在 NVS 保存后、PMIC 断电前调用并同步等待约 227 ms 确保播放完毕；
  - 棘轮：时钟设置滚轮跨档、电子书阅读页翻页/书架跨过书本中点、声光控制栏亮度/音量滑条每跨 5 个数值触发一次轻短“咔哒”；时钟滚轮/电子书/滑条均限制最短 30 ms 间隔。
- 不触发触觉的路径：列表/网格滚动、页面切换、环境光自动调亮度、程序化恢复/同步滑条、静音按钮、实体音量键调整音量。
- 开机未检测到 DA7280（I2C 失败等）时后台每 2 秒重试，不影响启动、UI 或音频；固件不操作 PMIC DCDC1。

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
- `version.txt` 当前为 **1.0.7**。

### 7.2 U4 蓝牙协处理器固件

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

U4 是 ESP32-U4WDH：4 MB 片内 3.3 V Flash，无 PSRAM，使用 Classic BT A2DP Source。当前 `u4_a2dp/version.txt` 为 **1.0.3**。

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
- U4 更新仅在蓝牙关闭时执行；U4 没有 factory 分区，两个 OTA 槽都坏只能 UART 恢复；
- P4 OTA 成功后通过 PMIC 整机重启；新 P4 镜像首次启动成功后标记有效，首次启动失败由 bootloader 回滚；
- 不支持 bootloader/分区表 OTA；分区表变化必须 USB 完整重烧；
- 首次启用 OTA/新工程名时必须 USB 完整烧录一次；P4 OTA 后将 otadata 指向 ota_0，若之后用 USB 烧录 factory，需要先擦 otadata `0x810000/0x2000`，否则仍可能启动 OTA 槽；
- U4 第一个支持 SDIO OTA 的固件必须先用 UART 烧录一次（旧固件只支持 UART）。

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
11. **摄像头模块**：OV5647 模块板载 25 MHz 晶振提供 XCLK；IO27（模块 CLK）和 IO29（模块 GPIO1/EN）由硬件上拉并与 P4 断开，固件不操作。IO28 检测脚要求模块侧 10 kΩ 下拉、P4 内部上拉（约 0.6 V）；不要加 4.7–10 kΩ 强外部上拉，否则分压进入不确定区。MIPI CSI 为 2-lane 差分直连；DW9714P 的 XSD 接 OV5647 GPIO0。IO30/31 预留给 PDM 麦克风，当前未接入。
12. **触觉供电与总线**：DA7280 挂在触摸 I2C0（400 kHz），与 CST820 共用总线和上拉，新增器件后需检查总线电容与连续触摸+震动压力下的稳定性；nIRQ 未使用，可悬空或仅留测试点。DA7280 由系统 3.3 V（DCDC1）常供；DCDC1 已由硬件/eFuse 配置为使能 3.3 V，固件不操作 PMIC DCDC1。

## 9. 已知限制

- 视频只支持 460×460 裸 MJPEG，不支持 MP4/H.264/HEVC。
- 图片查看器支持 460×460 及原生尺寸（最大约 1920×1080）baseline JPEG，不支持 PNG/HEIC/progressive；壁纸仍必须 460×460。
- 电子书只支持 UTF-8 TXT，不支持 EPUB/PDF/GBK。
- FLAC 最高 24-bit/96 kHz；WAV 最高 32-bit/192 kHz；176.4 kHz 未单独验证。
- 音频不支持 float WAV、ADPCM、A-law/μ-law、8-bit、多声道、DSD/DoP；不支持静默重采样。
- 蓝牙可转发音乐和视频音轨，但 A2DP 有 150–300 ms 延迟，视频口型会不同步；USB 声卡模式不转发蓝牙。
- USB 声卡固定 96 kHz/24-bit、无麦克风、非 192 kHz。
- 拍照仅支持 OV5647 单张 1920×1080 JPEG 和 DW9714P 点击对焦；不支持录像、PDM 麦克风录音、变焦、闪光灯和手动曝光；摄像头只在开机检测一次，不支持热插拔。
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

**固件版本显示 `V...(--)`**

- U4 版本未知或蓝牙未运行；开启蓝牙/完成 U4 握手后会更新；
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

本项目使用/整合了 ESP-IDF、LVGL、`esp_audio_codec`、minimp3、`usb_device_uac`、`esp_serial_slave_link`、Bosch BMI270 SensorAPI、Source Han Sans/Montserrat 字体、Python/Tkinter 以及可选的 PyInstaller（仅打包）等第三方组件。各组件和字体保留其原始许可证与版权声明；复制、分发或商业使用前请逐一核对对应目录中的 LICENSE/版权文件。PC 媒体转换工具不打包 FFmpeg，用户需自行安装并遵守所用 FFmpeg 构建的许可证。

本仓库当前未附带统一的 P4/U4 项目许可证文件；对外发布前请由项目维护者补充明确的开源许可证。
