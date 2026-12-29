# Hei Mao Pod

Hei Mao Pod 是一台基于 **ESP32-P4** 的 460×460 便携多媒体播放器：支持本地音乐、视频、图片、电子书、时钟/番茄钟/闹钟、拍照、锁屏动画、自定义壁纸、触觉反馈、USB 声卡、蓝牙音频、Wi-Fi 联网，以及连接电脑 DSH 的监控和语音输入。

本仓库包含：

- P4 主固件（`main/`）
- ESP32-U4WDH 蓝牙/Wi-Fi 协处理器固件（`u4_a2dp/`）
- DSH 设备桥接插件（`dsh-device-bridge/`）
- Windows 媒体转换工具（`HEI_MAO_POD_TOOL/`）
- 媒体索引脚本和主机测试

**不包含** PCB、原理图、外壳、物料清单、认证文件；硬件复刻请按本文的引脚和注意事项自行设计。DSH 语音识别使用的本地 faster-whisper 服务也不在仓库内，需要自行在电脑上部署。

> **当前分支说明**
>
> 当前 `feature/combined-mic-speaker-module` 分支把扬声器和麦克风整合为一个 **MAX98357A + SPK0838HT4H-1 组合音频模块**，等待新板实板验证；旧的独立扬声器/麦克风模块在该分支不再单独支持。`main` 分支仍保留旧独立模块方案。固件版本：P4 **1.3.4** / U4 **1.2.2**。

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
- **语音输入**：配合组合音频模块和电脑本地 faster-whisper 服务，把语音识别文字发送给 DSH 会话。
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

### 2.3 扩展音频模块

IO27~IO31 在音频模块和摄像头模块之间复用，**同一时间只能插一种模块**，只在开机时识别一次：

| 引脚 | 组合音频模块（当前分支：MAX98357A + SPK0838） |
| --- | --- |
| IO27 | MAX98357A DIN |
| IO28 | MAX98357A BCLK；模块上 10 kΩ 上拉到 3.3 V，同时用于识别 |
| IO29 | MAX98357A LRCLK |
| IO30 | SPK0838 麦克风 DATA |
| IO31 | SPK0838 麦克风 CLK |
| SD_MODE | 模块上用 634 kΩ 上拉到 3.3 V，固定选择 `(L/2 + R/2)` 常使能 |
| SELECT | 模块内接地（左声道） |

说明：

- MAX98357A 没有软件关断控制，停止时靠停止 BCLK 自动 standby；扬声器路由最高 96 kHz，插耳机时 CS43131 可支持到 192 kHz。
- 麦克风 PDM 使用 I2S0，本地播放固定在 I2S1，两者可以同时工作。
- 摄像头模块使用 IO28 10 kΩ 下拉识别，IO27/IO29 在摄像头模块下不要由 P4 驱动；摄像头和音频模块不能同时插。
- 如果使用 `main` 分支的旧独立模块：旧扬声器模块为 `IO27=DIN, IO28=BCLK, IO29=LRCLK, IO30=SD_MODE, IO31=检测上拉`；旧麦克风模块为 `IO30=DATA, IO31=CLK, IO28=检测上拉`。新旧模块不能混用。

### 2.4 电源与硬件注意事项

- CS43131 的 MCLK/BCLK/WS/DIN 需要 3.3 V→1.8 V 电平转换；DAC 侧不保留 24.576 MHz 有源晶振。
- AXP2101：DCDC4 供 DAC 1.8 V，ALDO3 供 U4 3.3 V；DCDC1 是系统 3.3 V 主供电，由硬件/eFuse 常开，**固件不配置 DCDC1**。
- DA7280 由系统 3.3 V 常供电，挂在触摸 I2C0 上。
- 摄像头模块的 IO27（CLK）和 IO29（GPIO1/EN）已硬件上拉并与 P4 断开，固件不会操作这两个脚。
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

每种媒体的要求：

- **音乐**：每个一级文件夹是一首歌，文件夹名显示为标题；音频取 `.mp3/.flac/.wav`，封面和歌词要与音频同主名。MP3 支持 32/44.1/48 kHz 16-bit；FLAC 最高 24-bit/96 kHz；WAV 支持 PCM 16/24/32-bit、单/双声道、32~192 kHz（176.4 kHz 未单独验证）。不做重采样，不支持的格式会报错。
- **封面/歌词**：音乐封面推荐 240×240 baseline JPEG（≤256 KiB）；LRC 为 UTF-8，最大 256 KiB；缺失不影响播放。
- **图片**：支持普通 baseline JPEG，不支持 PNG、HEIC、progressive JPEG；`cam`/`pictures` 每层最多 4096 张，单张最大 2 MiB；普通图片推荐 460×460，也支持相机 1920×1080 等原生尺寸等比显示；壁纸必须为 460×460 JPEG。
- **电子书**：UTF-8 TXT，最大 8 MiB；封面推荐 280×400 baseline JPEG，最大 512 KiB；不支持 GBK/EPUB/PDF。
- **视频**：一个视频一个文件夹，文件夹名与 `.mjpeg` 同名且必须带 `24fps`/`30fps`/`60fps`；视频为 460×460 baseline MJPEG；同名 WAV 使用 PCM 16/24/32-bit 单/双声道。建议用 PC 工具自动生成视频、音轨和 `.vix`。
- **锁屏动画**：`MEDIA/lock_scr/000.mjpeg`，460×460、60fps、≤4 秒、≤4 MiB；替换后重启，固件会导入 Flash，之后无 SD 卡也会播放。

### 3.1 PC 媒体转换工具（推荐）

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

- **无线网络**：短按切换开关，长按进入配网/扫描页；保存最近一个成功连接的网络，长按已保存卡片可取消保存；只支持 2.4 GHz 开放/WPA/WPA2。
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
3. 页面显示当前根会话的用户消息、步骤/耗时、编辑行数、最终回答；支持审批（允许本次/拒绝）、选项问答、停止本轮，任务结束会震动提醒。
4. 锁屏、熄屏、切走模式或 Wi-Fi 断开时会暂停网络连接；恢复条件后插件自动重连。
5. 配对信息保存在设备 NVS，切换/锁屏不丢失；设备不保存完整会话内容。

> DSH 链路是**明文局域网 TCP/UDP**，没有 TLS 或加密，只应在受信任的家庭/实验室局域网使用，不要把 TCP 47321 暴露到公网。

### 4.5 语音输入（DSH 监控）

需要当前分支的组合音频模块（麦克风）和电脑上运行的本地 faster-whisper sidecar（部署见第 7.2 节）：

1. 设备已连接电脑且 DSH 会话空闲时，右侧圆形按钮显示话筒图标；点击进入语音模式。
2. 按住下方话筒键说话，松开后自动上传识别；再次按住可继续识别，文字会**追加**到已有草稿后面；支持退格、发送和光标编辑。
3. 点击空白处/锁屏可收起语音模式但保留草稿；点击发送并提交成功后才清空草稿。
4. 录音最短 300 ms、最长 15 秒；识别由电脑本地 faster-whisper sidecar 完成，设备只发送 16 kHz 单声道 μ-law WAV，不把音频发到外网。

---

## 5. 蓝牙、Wi-Fi、USB 声卡与触觉

- **蓝牙**：U4 提供 A2DP Source，可把音乐和视频音轨转发到蓝牙耳机/音箱；A2DP 延迟约 150–300 ms，视频建议用本机扬声器/耳机；无音频约 5 秒后会暂停媒体流省电；蓝牙和 Wi-Fi 互斥，默认关闭。
- **Wi-Fi**：U4 提供 2.4 GHz STA；状态栏图标在拿到 IP 后显示；打开时自动连接已保存网络；与蓝牙互斥，不持久化开关状态。
- **USB 声卡**：左侧模式栏进入；固定 96 kHz/24-bit 立体声，无麦克风；Windows 10 1703+ 或 Linux UAC2；进入模式会暂停本地音乐，连接 PC 时充电电流临时降到约 300 mA。
- **触觉**：固定 137 Hz + 反相刹车波形；点击按下/松开、开关、滚轮/滑条/键盘棘轮、通知、计时/闹钟、开关机和插拔充电器都有对应震动；列表滚动、页面切换、环境光自动亮度不触发。

---

## 6. 构建、烧录与 OTA

### 6.1 P4 主固件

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

### 6.2 U4 协处理器固件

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

### 6.3 SD 卡 OTA

- 把 `Hei_Mao_Pod-Host.bin` 和/或 `Hei_Mao_Pod-Copr.bin` 放入 SD 卡 `HEI_MAO_POD_SYS/BIN/`。
- 开机时扫描一次；只有版本严格更高才弹窗提示。确认后先更新 U4（如需要），再更新 P4；U4 失败不会提交 P4。
- U4 更新必须在蓝牙和 Wi-Fi 都关闭时进行；U4 没有 factory 分区，两个 OTA 槽都损坏只能 UART 恢复。
- P4 每个 OTA 槽为 3.4375 MiB，P4 app 不能超过该大小；U4 每个 OTA 槽为 1.75 MiB。OTA 分区必须位于 16 MiB 以下，不支持 bootloader/分区表 OTA。
- P4 OTA 成功后通过 PMIC 整机重启；新镜像首次启动失败会由 bootloader 回滚。
- 首次启用 OTA、换新工程名或分区表变化时必须 USB 完整烧录一次；P4 OTA 后如果再用 USB 烧录，先擦除 `otadata` 区域 `0x810000/0x2000`，否则可能仍从 OTA 槽启动。
- 第一个支持 SDIO OTA 的 U4 固件必须先用 UART 烧录一次；支持 Wi-Fi 的 U4 固件需要包含 Wi-Fi 命令/事件（当前 1.2.2）。

---

## 7. DSH 插件与本地语音服务部署

### 7.1 DSH 插件（`dsh-device-bridge/`）

- 当前插件版本 `0.10.0`，纯 Node.js ESM，无 npm 依赖、无需构建；在 DSH Desktop 插件管理里添加 `dsh-device-bridge` 目录的绝对路径并重启 DSH。
- 插件针对 DSH Desktop `0.2.2-rc.1`（Host API `0.2.x`）编写；DSH 升级后需要重新确认接口兼容性。
- 插件提供左侧“设备控制台”和本机管理页，可搜索/配对/解除配对，以及“测试按键”模拟一轮不消耗 token 的会话；详细安装、配对、协议和测试说明见 `dsh-device-bridge/README.md`。
- 设备与电脑需在同一局域网，允许 UDP `47320`（发现）和 TCP `47321`（数据）；如果无法广播发现，可在控制台按 IP 搜索。设备仅在 DSH 监控模式前台、亮屏未锁屏且 Wi-Fi 已连接时启用网络。
- 环境变量：`DSH_DEVICE_BRIDGE_DISCOVERY_PORT`（默认 47320）、`DSH_DEVICE_BRIDGE_ADMIN_PORT`（默认 47322）、`DSH_DEVICE_BRIDGE_DATA_DIR`、`DSH_DEVICE_BRIDGE_PC_NAME`、`DSH_DEVICE_BRIDGE_WHISPER_DIR`（语音 sidecar 目录）。
- 明文协议提醒：配对 token 只用于免重复确认，不是加密边界；审批/问答、语音 WAV、识别文字和 prompt 均明文传输，只用于可信局域网。

### 7.2 本地 faster-whisper sidecar

仓库**不包含**语音识别服务实现；需要在运行 DSH 插件的电脑上部署一个本地 sidecar。推荐环境：

- Python 3.11 虚拟环境，安装 `faster-whisper`（含 `CTranslate2`、`onnxruntime`）、`FastAPI`、`uvicorn`、`python-multipart`；
- NVIDIA GPU + CUDA/cuDNN 运行库（CUDA float16 较快；CPU 用 `int8` 也可，但会明显变慢）；本地 `large-v3-turbo` 模型约 1.6 GB；
- 服务只监听回环 `127.0.0.1:9000`，需要提供两个 HTTP 接口：
  - `GET /health`：返回包含 `"status": "ok"` 的 JSON；
  - `POST /v1/audio/transcriptions`：接收 multipart/form-data，字段 `file`（16 kHz 单声道 μ-law WAV）、`language`（插件传 `zh`）、`response_format`（`json`），返回 `{"text":"识别出的文字"}`；空语音返回空字符串；
- 建议的识别配置（参考部署默认）：开启 Silero VAD（`vad_filter=True`）过滤静音，避免空录音产生“字幕志愿者/感谢观看”等 Whisper 幻觉；设置简体中文标点 `initial_prompt`（例如“请使用简体中文并正确添加逗号、句号等标点符号”），可改善标点但不保证所有短句都有标点；
- 在 sidecar 目录放置 `start-whisper.ps1`（启动服务并等待 `/health` 就绪后退出 0）和 `stop-whisper.ps1`（停止服务）；插件在第一次语音输入时会尝试按需启动它，退出时只停止自己启动的实例，不会开机自启，也不会杀掉手动启动的实例；
- 用插件环境变量 `DSH_DEVICE_BRIDGE_WHISPER_DIR` 指向你的 sidecar 目录（不设置时使用开发机默认示例路径 `F:\PROJECT\HEI_MAO_POD_2\dsh-whisper`，复制项目后请改成自己的路径）；
- 也可以不提供脚本，自己手动启动兼容服务并保持 `http://127.0.0.1:9000/health` 可访问；`start-whisper.ps1` / `stop-whisper.ps1` 的调用示例：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File "<sidecar目录>\start-whisper.ps1"
powershell -NoProfile -ExecutionPolicy Bypass -File "<sidecar目录>\stop-whisper.ps1"
```

- 调试时先检查 `http://127.0.0.1:9000/health`；如果 sidecar 修改过配置或代码，必须先停止再启动。识别失败时设备会保留输入草稿并显示中文错误，不会把音频发送到外网。

---

## 8. 复刻检查清单

1. **硬件版本**：当前固件要求 P4 输出 MCLK 到 CS43131 XTI（GPIO46 经 3.3 V→1.8 V 电平转换），DAC 侧不含有源晶振；旧板 DAC master 方案不适用。
2. **U4 烧录/eFuse**：PCB 必须引出 U4 UART0 TX/RX/GND，并提供 IO2 下拉、GPIO0 下拉、CHIP_PU 手动使能测试点；4-bit SDIO 按第 6.2 节烧写 3.3 V Flash eFuse（一次性不可逆）。
3. **SDIO 上拉**：4-bit SDIO 的 CLK/CMD/DAT0–3 需要 10–90 kΩ 上拉；P4 的 SDMMC slot1 通过 GPIO matrix 使用 GPIO14–19，SD 卡 slot0 使用固定引脚和 GPIO45。
4. **扩展模块插座**：IO27~IO31 在组合音频模块和摄像头模块间复用；摄像头模块的 IO27/IO29 必须保持硬件上拉/断开，P4 不驱动；同一时间只能插一种模块。
5. **I2C 总线**：I2C0（触摸 CST820、DA7280）与 I2C1（PMIC、CS43131、RTC、BMI270、摄像头 SCCB/VCM）不要混用；两组都有上拉和总线电容要求，新增器件后需验证连续触摸/震动稳定性。
6. **USB 与 I2S**：P4 USB 使用芯片专用 USB_DM/USB_DP 焊盘，不是 GPIO49/50；CS43131 I2S 使用 GPIO46/49/50/51，不要接错。
7. **电源**：AXP2101 DCDC4 供 DAC 1.8 V，ALDO3 供 U4 3.3 V；DCDC1 是系统 3.3 V 主供电，由硬件/eFuse 常开，固件不动 DCDC1；充电默认上限 800 mA，线性充电器实际电流受输入限流和温度调节影响。
8. **显示屏**：CO5300 MIPI-DSI，DPI 16 MHz / lane 320 Mbps 已验证；480 Mbps 会导致重启，不要未经测试提高。
9. **字体**：`font/` 是当前中文界面字库；自定义歌名/书名缺字时需用 LVGL 字体工具重新生成并更新字体分区，不能依赖内置 Montserrat 显示中文。
10. **SD 卡**：必须 FAT32，32/64 KiB 簇，不支持 exFAT；仓库不包含 PCB/原理图/外壳/认证文件，以上引脚来自固件配置，不替代完整电气设计。

---

## 9. 已知限制与常见问题

### 9.1 已知限制

- 视频只支持 460×460 裸 MJPEG，不支持 MP4/H.264/HEVC；图片只支持 baseline JPEG；电子书只支持 UTF-8 TXT。
- FLAC 最高 24-bit/96 kHz；WAV 最高 32-bit/192 kHz（176.4 kHz 未单独验证）；不支持静默重采样、float/ADPCM/A-law 等格式。
- 组合音频模块的扬声器路由最高 96 kHz；176.4/192 kHz WAV 需使用 CS43131 耳机路由。
- 蓝牙与 Wi-Fi 只能二选一；Wi-Fi 仅 2.4 GHz 开放/WPA/WPA2；蓝牙 A2DP 延迟较高，不建议用于视频同步监听。
- USB 声卡固定 96 kHz/24-bit、无麦克风；不支持 192 kHz。
- 拍照仅支持 OV5647 单张拍照和点击对焦，不支持录像、变焦、闪光灯；扩展模块只能在开机识别，不能热插拔。
- 当前分支组合音频模块尚待新板实板验证；旧独立扬声器/麦克风模块不再支持。
- DSH 大文本/发送步骤时锁屏再打开，仍偶发内存压力、Wi-Fi 断开或 SD 卡掉线的问题正在继续排查（已有一些缓解）。
- 本地语音 sidecar 不包含在仓库内，需要自行准备 Python/GPU 环境和模型。
- 本项目不是消费级认证成品；P4 MCLK 相噪/抖动、量产 EMC、176.4 kHz 等未完成正式测量。

### 9.2 常见问题

- **SD 卡无法挂载**：格式化为 FAT32（32/64 KiB 簇）；exFAT 不支持；换一张已知正常的卡排除老化/供电问题。
- **视频没画面/没声音/拖动不同步**：检查 `MEDIA/video/视频名_<fps>fps/` 文件夹和 `.mjpeg` 同名、帧率标记；音轨必须同名 PCM WAV；重新导出视频后重新生成 `.vix`。
- **音乐不显示或不播放**：检查 `MUSIC/<文件夹>/` 结构和音频扩展名；FLAC/WAV 超限或编码不支持时会拒绝播放；封面/歌词缺失不影响歌曲。
- **扩展模块不识别/没有扬声器或麦克风**：模块只在开机识别一次，需插好后重启；检查 IO28 上拉/下拉是否符合当前模块；组合模块和摄像头模块不能同时插入。
- **蓝牙找不到/连上又断开**：确认 U4 已完整烧录当前固件，检查 CHIP_PU/SDIO 上拉；换一个音箱交叉验证是否是耳机自身 wear/multipoint 行为。
- **Wi-Fi 搜索不到或连不上**：确认 U4 是支持 Wi-Fi 的固件且蓝牙已关闭；仅支持 2.4 GHz 开放/WPA/WPA2，不支持 WPA3-only、企业认证和 5 GHz；检查路由器 AP 隔离。
- **DSH 连不上/不弹配对**：确认设备在 DSH 模式前台、亮屏未锁屏且 Wi-Fi 已获得 IP；确认电脑防火墙允许 UDP 47320/TCP 47321；配对请求需在 60 秒内于设备弹窗确认。
- **语音识别失败/发送失败**：先检查 `http://127.0.0.1:9000/health`、sidecar 日志和模型路径；输入框会保留草稿并显示中文失败原因（无活动会话、任务运行中、审批挂起、超时等）。
- **OTA 没有提示**：固件的 bin 文件名需正确且版本号必须严格高于当前版本；U4 更新前关闭蓝牙和 Wi-Fi；首次启用 OTA 或换工程名需先 USB 完整烧录。

---

## 10. 第三方组件与许可

本项目使用/整合了 ESP-IDF、LVGL、`esp_audio_codec`、minimp3、`usb_device_uac`、`esp_serial_slave_link`、Bosch BMI270 SensorAPI、Source Han Sans/Montserrat 字体、Python/Tkinter 以及可选的 PyInstaller（仅打包）等第三方组件。本地语音识别使用 faster-whisper、CTranslate2、FastAPI/Uvicorn、NVIDIA CUDA 运行库和 Whisper 模型，均为可选外部部署，不包含在本仓库中。各组件和字体保留其原始许可证与版权声明；复制、分发或商业使用前请逐一核对对应目录中的 LICENSE/版权文件。PC 媒体转换工具不打包 FFmpeg，用户需自行安装并遵守所用 FFmpeg 构建的许可证。

本仓库当前未附带统一的 P4/U4 项目许可证文件；对外发布前请由项目维护者补充明确的开源许可证。
