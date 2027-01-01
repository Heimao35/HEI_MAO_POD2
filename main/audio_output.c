#include "audio_output.h"
#include "esp_attr.h"
#include "audio_pcm.h"
#include "audio_player.h"
#include "cs43131.h"
#include "speaker_module.h"
#include "microphone_module.h"
#include "music_library.h"
#include "sd_card.h"
#include "pmic_axp2101.h"
#include "driver/i2s_std.h"
#include "driver/gpio.h"
#include "esp_rom_gpio.h"
#include "soc/gpio_sig_map.h"
#include "esp_audio_simple_dec.h"
#include "audio_mp3.h"
#include "bt_audio.h"
#include "bt_audio_stream.h"
#include "esp_flac_dec.h"
#include "esp_heap_caps.h"
#include "esp_lvgl_port.h"
#include "esp_log.h"
#include "ui/ui_common.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>
#include <stdatomic.h>
#include <unistd.h>
#include <errno.h>

#define INPUT_BYTES (32U*1024U)
/* 2026-11-14：staging 16KiB -> 32KiB（按用户要求；16KiB 已实机验证）。
 *
 * 历史：最初为 16KiB；USB 声卡（UAC）常驻约 15.5KiB 内部 DMA（SPK FIFO
 * 6.4KiB + 两个 4KiB 任务栈），16KiB staging + 16KiB I2S DMA 会超出内部
 * DMA 余量（实测加 UAC 后只剩 15,215B，i2s_alloc_dma_desc 失败），因此
 * 降为 8KiB。
 *
 * 之后方案 A+ 把 video/img_view/ebook、sd_music、usb_audio、motion_sensor
 * 的任务栈移到 PSRAM，内部堆比旧固件多出约 62KiB；8->16KiB 实机正常，
 * 播放音乐时其它 SD 读写造成的轻微卡顿也消失。现在按用户要求再增至
 * 32KiB：相对 8KiB 多占 24KiB 内部 DMA，相对 16KiB 多占 16KiB。
 *
 * 32KiB 超过此前验证过的 16KiB 安全上限，UAC 初始化/首次播放的 DMA 余量
 * 会进一步收紧。必须实测 `i2s_alloc_dma_desc NO_MEM`、UAC 初始化失败、
 * 声卡模式杂音/掉线；若出现，先退回 16KiB（不是直接退回 8KiB），并记录
 * UAC 前后的 MALLOC_CAP_DMA free/largest。不要无测量继续增大。 */
#define READ_BYTES (32U*1024U)
#define SECTOR_BYTES 512U
#define IO_ALIGNMENT 64U
#define OUTPUT_MAX_BYTES (65536U*2U*4U) /* FLAC最大块65535帧，双声道32bit */
#define IRQ_GPIO 53
#define QUIESCE_REQUEST 1U
#define QUIESCE_ACK 2U
#define WORKER_BUSY 4U
#define SLEEP_REQUEST 8U
#define REQUEST_MASK (QUIESCE_REQUEST|SLEEP_REQUEST)
/* 音频 PCM 供给是实时路径；图片/视频/蓝牙 worker 都是优先级5。
 * 先只把音频任务提高到6，观察短时SD读锁竞争是否改善。 */
#define AUDIO_TASK_PRIO 6U
/* 读取压缩数据时等 SD 锁的上限。原来只有5ms：大文件分块读取时单块耗
 * 时就有几十毫秒，音频在块中途超时、睡2ms后重试，很容易正好错过放锁
 * 的那一瞬间；实测打开一本940KB的书时，音频连续约1.2s一次都没拿到锁，
 * 64KiB PCM环被唱空。现在等待上限覆盖一整个数据块（32KiB；对齐缓冲后
 * 实测约8-16ms，退回逐扇区慢路径约40ms），留足余量覆盖更慢的卡。块间
 * 放锁时FreeRTOS会把锁直接交给正在等待的音频任务（优先级6 > 读取方5），
 * 不再靠重试去碰运气。此上限只约束取锁，不约束已经开始的实际读取耗时。 */
#define AUDIO_SD_LOCK_MS 150U
static const char *TAG="audio_output";
static TaskHandle_t s_task;
static portMUX_TYPE s_cmd_mux=portMUX_INITIALIZER_UNLOCKED;
typedef struct {uint32_t serial,index,generation,request;bool play;} command_t;
static command_t s_cmd={.index=UINT32_MAX};
static atomic_uint s_quiesce,s_volume=50,s_position,s_duration;
static atomic_bool s_playing,s_active,s_finished,s_detached;
static command_t s_current={.index=UINT32_MAX};
static DRAM_ATTR audio_pcm_t s_pcm; /* ISR触及的数据及ring均驻留内部SRAM */
static uint8_t *s_ring,*s_input,*s_output,*s_io;
static uint32_t s_tx_rate;
static bool s_dma_primed;
static uint64_t s_read_base;
static size_t s_read_size;
/* 实验分支：P4 I2S master 同时输出 MCLK 给 CS43131 XTI。
 * GPIO46 在板上飞线经电平转换接 DAC XTI；DAC 侧有源晶振已移除。
 * 该 MCLK 必须按采样率输出 22.5792/24.576MHz，不能输出 P4 BCLK 的任意值。 */
#define AUDIO_I2S_MCLK_GPIO 46
#define AUDIO_I2S_BCLK_GPIO 51
#define AUDIO_I2S_WS_GPIO   50
#define AUDIO_I2S_DOUT_GPIO 49
static size_t s_output_capacity;
static FILE *s_file; /* 仅在SD锁内访问，包括卸载回调；不将指针交给UI。 */
static uint64_t s_file_size,s_file_offset,s_sent_total;
static uint8_t s_flac_header[42];
static bool s_flac_prefix,s_mp3_session,s_wav;
static uint32_t s_last_sent;
/* 解码器驻留标记：只由音频 worker 更新，其他任务只读。
 * 音乐解码器打开后内部堆只剩十几 KiB、最大连续块约 9 KiB（实机日志），
 * 12/16 KiB 的模式 worker 栈无法再重建；UI 用这个快照决定能否销毁 worker。 */
static atomic_bool s_decoder_open;
static esp_audio_simple_dec_handle_t s_decoder;
static esp_audio_simple_dec_raw_t s_raw;
static esp_audio_simple_dec_info_t s_format;
static size_t s_pcm_bytes,s_pcm_offset;
static bool s_input_eof,s_decode_eof,s_dac_ready,s_tx_on,s_format_ready;
static bool session_open_now(void)
{return s_decoder!=NULL || s_wav;}
static i2s_chan_handle_t s_tx;
static TickType_t s_poll_at,s_retry_at;
static bool s_have_retry,s_hp_dirty,s_hp;
/* 本地输出路由（仅 audio worker 读写）：
 * - s_route_speaker 表示 s_tx 当前 GPIO 配置为 MAX98357A（IO27/28/29，
 *   无 MCLK）还是 CS43131（GPIO46/51/50/49）；两者互斥，复用同一个
 *   I2S TX channel/DMA，不增加内部 DMA 占用。
 * - s_applied_key 缓存已写入硬件的音量状态（bit8=蓝牙连接），避免每轮
 *   重复写 CS43131 I2C/刷新扬声器增益；路由或 TX 启停时置 UINT32_MAX
 *   强制重新应用。
 * - s_speaker_enabled 缓存扬声器逻辑使能状态；组合模块 SD_MODE 硬件固定
 *   常使能，静音由 PCM 数字增益和停止 I2S 时钟完成，不再写 GPIO。 */
static bool s_route_speaker,s_speaker_enabled;
static unsigned s_applied_key=UINT32_MAX;
/* 视频 PCM 模式：共用同一 I2S/DAC/ring，但生产者是视频 worker。
 * s_video_cmd 与音乐命令共用 s_cmd_mux；serial 只用于 open/close，
 * play/flush/eof 用独立原子量，避免频繁重配 I2S。 */
typedef struct {uint32_t serial;bool active,play;uint32_t rate;uint8_t channels,bits;
    uint32_t start_bytes;bool no_bluetooth;} video_command_t;
static video_command_t s_video_cmd;
static uint32_t s_video_serial;              /* worker 已处理的 serial */
static bool s_video_worker_active;           /* worker-only：stop_tx 不更新音乐进度 */
static TickType_t s_video_diag_at;           /* worker-only 5s 视频PCM诊断 */
static atomic_uint s_video_ack;              /* worker 已回应到 serial */
static atomic_bool s_video_failed;           /* 本会话配置失败 */
static atomic_bool s_video_eof_req;
static atomic_bool s_video_started;          /* TX 已启动 */
static atomic_uint s_video_flush_req,s_video_flush_ack;
static atomic_uint s_video_rate_pub,s_video_frame_bytes_pub,s_video_bits_pub,s_video_ch_pub;
/* USB声卡会话：不向蓝牙转发PCM，并使用配置的启动水位。生产者(TinyUSB
 * 任务)和音频worker不同核，因此用原子量而不是命令结构体传递。 */
static atomic_bool s_video_no_bt;
/* 只在音频任务中计时、每 5s 汇总，ISR 仅维护内部 SRAM 中的无锁计数。
 * max 是单次最大墙钟耗时（包括抢占），work 是本窗口各阶段累计墙钟耗时；
 * decoded 是这些解码调用产出的音频时长，不能把单次 67ms 直接当成实时率。
 * 例如一次产出 8192 帧/96kHz = 85.3ms，67ms 解码本身仍快于实时，但需要
 * 足够储备覆盖这个突发；若 work 长期超过 decoded，再考虑解码器吞吐问题。 */
static TickType_t s_diag_at,s_read_max,s_decode_max,s_push_max,s_step_max,s_poll_max;
static uint64_t s_read_ticks,s_decode_ticks,s_push_ticks,s_decoded_frames;
static uint32_t s_diag_underrun,s_decode_peak_frames;
/* SD 锁等待单独统计：read_ticks 把成功读取和等锁超时混在一起，无法区分
 * “读得慢”和“根本拿不到锁”。timeouts 窗口内非零说明有别的任务长持锁。 */
static TickType_t s_lock_max;
static uint32_t s_lock_timeouts;
/* A2DP 已连接时本机 DAC 静音，但 I2S/DMA 继续运行以维持视频主时钟和
 * 音乐进度；蓝牙断开后恢复用户音量。 */
static unsigned dac_volume(void)
{
    return bt_audio_is_connected()?0:atomic_load(&s_volume);
}
/* 本地输出优先级：蓝牙已连接时本地静音（由 local_volume_apply 处理）；
 * 否则插耳机走 CS43131；否则若插入扬声器模块走 MAX98357A；没有扬声器
 * 模块时保持原行为（CS43131，即使未插耳机）。 */
static bool speaker_route_selected(void)
{
    return speaker_module_is_present() && !s_hp;
}
/* 与蓝牙 PCM 路径一致的 Q15 线性增益：0..100 -> 0..32768。 */
static uint16_t volume_to_q15(unsigned volume)
{
    if(volume>100U)volume=100U;
    return (uint16_t)((volume*32768U+50U)/100U);
}
/* 更新 MAX98357A 逻辑使能状态；组合模块 SD_MODE 固定 634 kΩ 常使能，
 * speaker_module_set_enabled() 不再驱动 GPIO。失败时不更新缓存。 */
static esp_err_t speaker_amp_set(bool enable)
{
    if(!speaker_module_is_present())return ESP_OK;
    if(s_speaker_enabled==enable)return ESP_OK;
    esp_err_t ret=speaker_module_set_enabled(enable);
    if(ret==ESP_OK)s_speaker_enabled=enable;
    else ESP_LOGW(TAG,"Speaker SD_MODE -> %d failed: %s",enable?1:0,esp_err_to_name(ret));
    return ret;
}
/* 把当前用户音量/静音和蓝牙状态应用到当前本地输出后端。
 * - CS43131：保持现有硬件数字衰减行为；蓝牙连接时传 0 静音。
 * - MAX98357A：芯片无音量寄存器，用 audio_pcm Q15 数字增益控制响度；
 *   蓝牙连接时 gain=0 静音（组合模块 SD_MODE 硬件常使能，无软件关断脚），
 *   断开后自动恢复用户音量；停止/切换路由时停止 BCLK 由芯片自动 standby。
 * 返回非 ESP_OK 时调用方按现有播放失败/视频重试策略处理。 */
static esp_err_t local_volume_apply(void)
{
    const unsigned vol=atomic_load(&s_volume);
    const bool bt=bt_audio_is_connected();
    const unsigned key=vol|(bt?0x100U:0U);
    if(key==s_applied_key)return ESP_OK;
    esp_err_t ret;
    if(s_route_speaker) {
        ret=speaker_amp_set(!bt);
        if(ret!=ESP_OK)return ret;
        audio_pcm_set_gain(&s_pcm,volume_to_q15(bt?0U:vol));
    } else {
        unsigned v=dac_volume();
        ret=cs43131_volume(v,v==0);
        if(ret!=ESP_OK)return ret;
    }
    s_applied_key=key;
    return ESP_OK;
}
static TickType_t record_max(TickType_t *maximum,TickType_t start)
{
    TickType_t elapsed=xTaskGetTickCount()-start;
    if(elapsed>*maximum)*maximum=elapsed;
    return elapsed;
}
static void reset_diagnostics(void)
{
    s_diag_at=xTaskGetTickCount();
    s_diag_underrun=atomic_load(&s_pcm.underrun_frames);
    atomic_store(&s_pcm.min_queued_bytes,AUDIO_RING_BYTES);
    s_read_max=s_decode_max=s_push_max=s_step_max=s_poll_max=0;
    s_read_ticks=s_decode_ticks=s_push_ticks=s_decoded_frames=0;
    s_decode_peak_frames=0;
    s_lock_max=0;s_lock_timeouts=0;
    audio_mp3_take_stats();
}
static void report_diagnostics(void)
{
    TickType_t now=xTaskGetTickCount();
    if(!s_tx_on || (TickType_t)(now-s_diag_at)<pdMS_TO_TICKS(5000))return;
    uint32_t missing=atomic_load(&s_pcm.underrun_frames);
    unsigned minimum=atomic_exchange(&s_pcm.min_queued_bytes,AUDIO_RING_BYTES);
    ESP_LOGI(TAG,"Audio: %luHz, queued=%uB, min=%uB, underrun=%lu frames/%lums, max read/decode/push/step/poll=%lu/%lu/%lu/%lu/%lu ms",
        (unsigned long)s_format.sample_rate,(unsigned)audio_pcm_queued(&s_pcm),minimum,
        (unsigned long)(missing-s_diag_underrun),
        (unsigned long)((now-s_diag_at)*portTICK_PERIOD_MS),
        (unsigned long)(s_read_max*portTICK_PERIOD_MS),
        (unsigned long)(s_decode_max*portTICK_PERIOD_MS),
        (unsigned long)(s_push_max*portTICK_PERIOD_MS),
        (unsigned long)(s_step_max*portTICK_PERIOD_MS),
        (unsigned long)(s_poll_max*portTICK_PERIOD_MS));
    ESP_LOGI(TAG,"Audio work: read/decode/push=%lu/%lu/%lu ms, decoded=%lu ms, peak decode=%lu frames/%lu ms",
        (unsigned long)(s_read_ticks*portTICK_PERIOD_MS),
        (unsigned long)(s_decode_ticks*portTICK_PERIOD_MS),
        (unsigned long)(s_push_ticks*portTICK_PERIOD_MS),
        (unsigned long)(s_decoded_frames*1000/s_format.sample_rate),
        (unsigned long)s_decode_peak_frames,(unsigned long)(s_decode_max*portTICK_PERIOD_MS));
    /* 只在明显等锁或发生超时时打印，避免每个窗口多一行日志。 */
    if(s_lock_max*portTICK_PERIOD_MS>=10 || s_lock_timeouts)
        ESP_LOGI(TAG,"SD lock: max wait=%lu ms, timeouts=%lu",
            (unsigned long)(s_lock_max*portTICK_PERIOD_MS),
            (unsigned long)s_lock_timeouts);
    audio_mp3_stats_t mp3=audio_mp3_take_stats();
    if(s_mp3_session)ESP_LOGI(TAG,"MP3 core: calls=%lu, work=%lu ms, max=%lu ms",
        (unsigned long)mp3.calls,(unsigned long)(mp3.core_ticks*portTICK_PERIOD_MS),
        (unsigned long)(mp3.max_core_ticks*portTICK_PERIOD_MS));
    s_diag_underrun=missing;s_diag_at=now;
    s_read_max=s_decode_max=s_push_max=s_step_max=s_poll_max=0;
    s_read_ticks=s_decode_ticks=s_push_ticks=s_decoded_frames=0;
    s_decode_peak_frames=0;
    s_lock_max=0;s_lock_timeouts=0;
}

static command_t command(void)
{
    portENTER_CRITICAL(&s_cmd_mux);command_t c=s_cmd;portEXIT_CRITICAL(&s_cmd_mux);return c;
}
static video_command_t video_command(void)
{
    portENTER_CRITICAL(&s_cmd_mux);
    video_command_t v=s_video_cmd;
    portEXIT_CRITICAL(&s_cmd_mux);
    return v;
}
static void notify(void) {if(s_task)xTaskNotifyGive(s_task);}
void audio_output_select(uint32_t index,uint32_t generation,bool autoplay)
{
    portENTER_CRITICAL(&s_cmd_mux);
    ++s_cmd.serial;++s_cmd.request;s_cmd.index=index;s_cmd.generation=generation;s_cmd.play=autoplay && index!=UINT32_MAX;
    atomic_store(&s_position,0);atomic_store(&s_duration,0);atomic_store(&s_finished,false);
    atomic_store(&s_playing,false);
    portEXIT_CRITICAL(&s_cmd_mux);notify();
}
void audio_output_toggle(void)
{
    portENTER_CRITICAL(&s_cmd_mux);
    ++s_cmd.request;
    if(s_cmd.index!=UINT32_MAX)s_cmd.play=!s_cmd.play;
    atomic_store(&s_finished,false);
    portEXIT_CRITICAL(&s_cmd_mux);notify();
}
void audio_output_set_playing(bool play)
{
    portENTER_CRITICAL(&s_cmd_mux);
    ++s_cmd.request;
    s_cmd.play=play && s_cmd.index!=UINT32_MAX;
    atomic_store(&s_finished,false);
    portEXIT_CRITICAL(&s_cmd_mux);notify();
}
void audio_output_set_volume(uint8_t volume)
{
    volume=volume>100?100:volume;
    atomic_store(&s_volume,volume);
    /* 用户音量同时保存为 A2DP 绝对音量意图；实际蓝牙响度由 P4 侧
     * 16-bit PCM 增益控制，兼容不执行 AVRCP 音量的音箱。 */
    bt_audio_set_volume(volume,volume==0);
    bt_stream_set_volume(volume,volume==0);
    notify();
}
uint32_t audio_output_time_ms(void) {return atomic_load(&s_position);}
uint32_t audio_output_duration_sec(void) {return atomic_load(&s_duration);}
bool audio_output_is_play_requested(void) {return command().play;}
bool audio_output_is_playing(void) {return atomic_load(&s_playing) && command().play;}
bool audio_output_is_active(void)
{
    /* 自然结束等待续播的事件也需要 CPU；显式播放/暂停/选歌均清除此
     * 事件。不能在媒体 worker 尚未接力前误把曲间空隙当成空闲睡眠。 */
    return s_task && (atomic_load(&s_active)||command().play||atomic_load(&s_finished));
}
bool audio_output_session_open(void) {return atomic_load(&s_decoder_open);}
bool audio_output_take_finished(void) {return atomic_exchange(&s_finished,false);}
static bool request_quiescence(unsigned owner,bool pause)
{
    if(!s_task)return true;
    if(pause) {
        unsigned before=atomic_fetch_or(&s_quiesce,owner);notify();
        return (before&QUIESCE_ACK)!=0;
    }
    /* 只释放自己的所有权。ACK由worker以CAS撤销，避免新请求在ACK撤销与
     * 开始I/O的缝隙中误判空闲；睡眠恢复不能撤销正在执行的关机屏障。 */
    atomic_fetch_and(&s_quiesce,~owner);notify();return true;
}
bool audio_output_quiesce(bool pause) {return request_quiescence(QUIESCE_REQUEST,pause);}
bool audio_output_sleep(bool pause) {return request_quiescence(SLEEP_REQUEST,pause);}
static void IRAM_ATTR dac_irq(void *arg)
{
    (void)arg;BaseType_t wake=pdFALSE;
    if(s_task)vTaskNotifyGiveFromISR(s_task,&wake);
    if(wake)portYIELD_FROM_ISR();
}
static bool IRAM_ATTR dma_sent(i2s_chan_handle_t handle,i2s_event_data_t *event,void *arg)
{
    (void)handle;(void)arg;
    /* ISR最多搬运2048字节，不读取PSRAM/SD/I2C。达到低水位时通知生产者，
     * 满队列上的任务真正阻塞，避免taskYIELD后继续抢占低优先级任务。
     * 由I2S驱动根据返回值执行ISR调度。 */
    audio_pcm_dma(&s_pcm,event->dma_buf,event->size);
    BaseType_t wake=pdFALSE;
    if(s_task && atomic_load_explicit(&s_pcm.feed,memory_order_acquire) &&
       audio_pcm_queued(&s_pcm)<=AUDIO_PCM_LOW_BYTES)
        vTaskNotifyGiveFromISR(s_task,&wake);
    return wake==pdTRUE;
}
static void detach_file(void)
{
    if(s_file) {fclose(s_file);s_file=NULL;}
    atomic_store(&s_detached,true);
}
static bool close_file(void)
{
    if(!sd_card_io_lock(pdMS_TO_TICKS(100)))return false;
    if(s_file) {fclose(s_file);s_file=NULL;}
    sd_card_io_unlock();return true;
}
static bool card_current(void)
{
    return sd_card_is_present() && sd_card_is_mounted() &&
           sd_card_get_generation()==s_current.generation && !atomic_load(&s_detached);
}
static void update_position(void)
{
    uint32_t now=atomic_load_explicit(&s_pcm.sent,memory_order_acquire);
    s_sent_total+=(uint32_t)(now-s_last_sent);s_last_sent=now;
    if(!s_format.sample_rate)return;
    uint64_t ms=s_sent_total*1000/s_format.sample_rate;
    portENTER_CRITICAL(&s_cmd_mux);
    if(s_cmd.serial==s_current.serial)atomic_store(&s_position,ms>UINT32_MAX?UINT32_MAX:(uint32_t)ms);
    portEXIT_CRITICAL(&s_cmd_mux);
}
static void stop_tx(void)
{
    atomic_store_explicit(&s_pcm.feed,false,memory_order_release);
    /* 暂停/停止时清空蓝牙侧残留 PCM，恢复播放不能从旧位置继续。 */
    bt_stream_reset();
    s_applied_key=UINT32_MAX; /* 下次启动必须重新应用音量/SD_MODE */
    if(s_tx_on) {
        if(s_route_speaker) {
            /* 扬声器路由：先把数字增益清零再停 I2S；组合模块 SD_MODE
             * 固定常使能，停止 BCLK 后 MAX98357A 自动进入 standby。
             * 不调用 cs43131_stop()（DAC 当前并未 prepare/start，调用会
             * 误改 CS43131 状态）。 */
            audio_pcm_set_gain(&s_pcm,0);
            (void)speaker_amp_set(false);
            i2s_channel_disable(s_tx);s_tx_on=false;
        } else {
            /* mute ramp期间DAC继续供时钟，已经排入DMA的有效样本仍计入进度。
             * 新ring数据停止进入DMA，所以暂停后保留的PCM不会被静音消耗。 */
            esp_err_t ret=cs43131_stop();
            if(ret!=ESP_OK) {ESP_LOGW(TAG,"DAC stop: %s",esp_err_to_name(ret));cs43131_abort();s_dac_ready=false;}
            i2s_channel_disable(s_tx);s_tx_on=false;
        }
    }
    /* 视频会话的帧数不属于音乐进度，不能改写音乐进度条/续播位置。 */
    if(!s_video_worker_active) update_position();
    atomic_store(&s_playing,false);atomic_store(&s_active,false);
}
static bool close_session(void)
{
    stop_tx();
    if(!close_file())return false;
    if(s_decoder) {
        esp_audio_simple_dec_close(s_decoder);s_decoder=NULL;
    }
    s_wav=false;
    atomic_store(&s_decoder_open,false);
    memset(&s_raw,0,sizeof(s_raw));memset(&s_format,0,sizeof(s_format));
    s_pcm_bytes=s_pcm_offset=0;s_file_offset=0;s_sent_total=0;s_last_sent=0;
    s_read_size=0;
    s_input_eof=s_decode_eof=s_format_ready=s_flac_prefix=false;
    audio_pcm_reset(&s_pcm,s_ring);
    bt_stream_reset();
    reset_diagnostics();
    return true;
}
/* 只保留fLaC+STREAMINFO供解码器使用；流式跳过PICTURE/SEEKTABLE等块。
 * 元数据块可达16MiB，不能让通用parser为一张内嵌图片缓存整块。这里只用
 * 42+4字节固定存储并按文件偏移跳过，绝不改写SD文件；独立JPG照常用于UI。
 * 调用时持有SD锁；限制块数和偏移，损坏文件不能无限占锁或seek越界。 */
static esp_err_t skip_flac_metadata(void)
{
    if(fseeko(s_file,0,SEEK_SET)!=0 || fread(s_flac_header,1,42,s_file)!=42 ||
       memcmp(s_flac_header,"fLaC",4) || (s_flac_header[4]&0x7f) ||
       s_flac_header[5] || s_flac_header[6] || s_flac_header[7]!=34)return ESP_ERR_INVALID_RESPONSE;
    bool last=(s_flac_header[4]&0x80)!=0;
    uint64_t offset=42;
    for(unsigned block=0;!last && block<1024;++block) {
        uint8_t h[4];
        if(offset+4>s_file_size || fread(h,1,4,s_file)!=4)return ESP_ERR_INVALID_RESPONSE;
        uint32_t size=(uint32_t)h[1]<<16|h[2]<<8|h[3];
        if((h[0]&0x7f)==127 || offset+4+size>s_file_size)return ESP_ERR_INVALID_RESPONSE;
        offset+=4+size;last=(h[0]&0x80)!=0;
        if(fseeko(s_file,(off_t)offset,SEEK_SET)!=0)return ESP_FAIL;
    }
    if(!last)return ESP_ERR_NOT_SUPPORTED;
    s_flac_header[4]|=0x80; /* virtual stream: STREAMINFO is the last metadata block */
    s_flac_prefix=true;s_file_offset=offset;
    return ESP_OK;
}

/* MP3的APIC封面通常在ID3v2内。跳过整段tag，不让它进入解码器缓存；
 * ID3v1尾标签也不当成待解码音频。文件偏移仍是物理64位偏移，方便暂停恢复。 */
static esp_err_t skip_mp3_metadata(void)
{
    uint8_t h[10];uint64_t offset=0;
    if(fseeko(s_file,0,SEEK_SET)!=0 || fread(h,1,10,s_file)!=10)return ESP_ERR_INVALID_RESPONSE;
    if(!memcmp(h,"ID3",3)) {
        if((h[6]|h[7]|h[8]|h[9])&0x80)return ESP_ERR_INVALID_RESPONSE;
        offset=10+((uint32_t)h[6]<<21|h[7]<<14|h[8]<<7|h[9]);
        if(h[3]==4 && (h[5]&0x10))offset+=10;
    }
    if(s_file_size>=128 && fseeko(s_file,(off_t)(s_file_size-128),SEEK_SET)==0 &&
       fread(h,1,3,s_file)==3 && !memcmp(h,"TAG",3))s_file_size-=128;
    if(offset>=s_file_size)return ESP_ERR_INVALID_RESPONSE;
    if(fseeko(s_file,(off_t)offset,SEEK_SET)!=0)return ESP_FAIL;
    s_file_offset=offset;return ESP_OK;
}

/* open_session 需要在打开 FLAC/MP3 解码器之前预留 I2S 通道；这两个
 * 辅助函数定义在文件后面，先声明。 */
static bool supported_rate(uint32_t rate);
static bool i2s_rate_supported(uint32_t rate);
static esp_err_t create_tx(uint32_t sample_rate);
static esp_err_t configure_tx(void);

static esp_err_t open_session(command_t c)
{
    if(!sd_card_io_lock(pdMS_TO_TICKS(100)))return ESP_ERR_TIMEOUT;
    esp_err_t ret=ESP_ERR_INVALID_STATE;
    music_item_t item;char path[MUSIC_PATH_MAX];audio_file_info_t info={0};
    if(sd_card_is_present() && sd_card_is_mounted() && sd_card_get_generation()==c.generation) {
        ret=music_library_get_item(c.index,&item);
        if(ret==ESP_OK)ret=music_library_make_path(&item,item.audio,path,sizeof(path));
        if(ret==ESP_OK)ret=audio_player_probe(path,&info);
        /* 解码开销策略：FLAC 最高 24bit/96kHz；WAV 是 PCM 直通，允许到
         * 32bit/192kHz。限制在打开解码器/文件前生效，避免高码率 FLAC
         * 先占用解码器再失败。 */
        if(ret==ESP_OK && info.is_flac &&
           (info.sample_rate>96000U || info.bits_per_sample>24U)) {
            ESP_LOGW(TAG,"FLAC %luHz/%ubit exceeds limit 96kHz/24bit",
                     (unsigned long)info.sample_rate,info.bits_per_sample);
            ret=ESP_ERR_NOT_SUPPORTED;
        }
        if(ret==ESP_OK && info.is_flac && (info.channels>2 ||
           (info.bits_per_sample!=16 && info.bits_per_sample!=24 && info.bits_per_sample!=32)))
            ret=ESP_ERR_NOT_SUPPORTED;
        if(ret==ESP_OK && info.is_wav &&
           ((info.channels!=1 && info.channels!=2) ||
            (info.bits_per_sample!=16 && info.bits_per_sample!=24 &&
             info.bits_per_sample!=32) || info.data_bytes==0)) {
            ESP_LOGW(TAG,"WAV format unsupported: ch=%u bits=%u bytes=%llu",
                     info.channels,info.bits_per_sample,
                     (unsigned long long)info.data_bytes);
            ret=ESP_ERR_NOT_SUPPORTED;
        }
        if(ret==ESP_OK && info.is_wav &&
           (info.sample_rate>192000U || info.bits_per_sample>32U)) {
            ESP_LOGW(TAG,"WAV %luHz/%ubit exceeds limit 192kHz/32bit",
                     (unsigned long)info.sample_rate,info.bits_per_sample);
            ret=ESP_ERR_NOT_SUPPORTED;
        }
        if(ret==ESP_OK && !i2s_rate_supported(info.sample_rate)) {
            /* 实验分支：P4 已是 I2S master，所有 supported_rate() 都可配置；
             * 这里只拒绝真正未列出的采样率。 */
            ESP_LOGW(TAG,"%s %luHz unsupported sample rate",
                     info.is_wav?"WAV":"audio",(unsigned long)info.sample_rate);
            ret=ESP_ERR_NOT_SUPPORTED;
        }
        /* 扬声器模块（MAX98357A）最高 96 kHz；无耳机且无扬声器模块时仍按
         * 原 CS43131 路径，不受此限制。192 kHz WAV 在扬声器路由下明确拒绝，
         * 不做静默重采样；插入耳机后可重新播放。 */
        if(ret==ESP_OK && speaker_route_selected() &&
           info.sample_rate>SPEAKER_MODULE_MAX_SAMPLE_RATE_HZ) {
            ESP_LOGW(TAG,"Speaker module max %uHz; %s %luHz requires headphones",
                     (unsigned)SPEAKER_MODULE_MAX_SAMPLE_RATE_HZ,
                     info.is_wav?"WAV":"audio",(unsigned long)info.sample_rate);
            ret=ESP_ERR_NOT_SUPPORTED;
        }
        if(ret==ESP_OK) {
            s_file=fopen(path,"rb");
            if(!s_file)ret=ESP_FAIL;
            else {
                /* 先禁用stdio预读，后续read(fileno)与定位共享同一物理位置。
                 * 热路径按扇区边界读入独立DMA staging，不让parser余量影响对齐。 */
                setvbuf(s_file,NULL,_IONBF,0);
                s_file_size=info.file_size;s_file_offset=0;s_read_size=0;
                s_raw.len=0;s_input_eof=false;s_decode_eof=false;
                s_format_ready=false;s_flac_prefix=false;s_wav=false;
                if(info.is_wav) {
                    /* data chunk 起点；读取到 data 末尾，不把尾块/padding 当 PCM。 */
                    s_file_offset=info.data_offset;
                    s_file_size=info.data_offset+info.data_bytes;
                    if(s_file_size>info.file_size)s_file_size=info.file_size;
                } else {
                    ret=info.is_flac?skip_flac_metadata():skip_mp3_metadata();
                }
                if(!c.play || ret!=ESP_OK) {fclose(s_file);s_file=NULL;}
            }
        }
    }
    sd_card_io_unlock();
    if(ret!=ESP_OK)return ret;
    s_current=c;
    atomic_store(&s_detached,false);
    s_mp3_session=!info.is_flac && !info.is_wav;
    /* 时长/位置来自 probe，选中但未播放时也要先发布给界面。 */
    portENTER_CRITICAL(&s_cmd_mux);
    if(s_cmd.serial==c.serial) {
        atomic_store(&s_duration,(uint32_t)(info.duration_ms/1000));
        atomic_store(&s_position,0);
    }
    portEXIT_CRITICAL(&s_cmd_mux);
    /* 仅选中/开机恢复：只做 probe，不打开音频解码器。
     * FLAC/MP3 解码器打开后其内部缓冲会一直占用内部堆，直到首次播放；
     * 首次播放再申请 I2S 的 8×2KiB MALLOC_CAP_DMA|INTERNAL 缓冲时就会
     * 出现 i2s_alloc_dma_desc NO_MEM。现在真正播放时会以 play=true 重新
     * 调用本函数，先 create_tx() 再打开解码器，避免这种顺序问题；空闲期
     * 也少占一份解码器内存。2026-11-14 起移除了 NO_MEM 的自动重试：
     * 若仍分配失败会直接走 fail_current，便于串口定位。
     * 暂停/恢复不受影响：已播放的会话暂停时不会重新进入本函数。 */
    if(!c.play) return ESP_OK;
    /* WAV 是 PCM 直通：没有解码器状态，直接用 probe 的格式配置 I2S，
     * 之后由 wav_decode_step 从 s_input 推原始帧。 */
    if(info.is_wav) {
        memset(&s_format,0,sizeof(s_format));
        s_format.sample_rate=info.sample_rate;
        s_format.channel=info.channels;
        s_format.bits_per_sample=info.bits_per_sample;
        s_format_ready=true;
        esp_err_t tx_ret=configure_tx();
        if(tx_ret!=ESP_OK)return tx_ret;
        s_wav=true;
        s_pcm_bytes=s_pcm_offset=0;
        s_decoded_frames=0;
        atomic_store(&s_decoder_open,true);
        return ESP_OK;
    }
    /* 真正的播放请求：在打开解码器之前先预留 I2S 通道和 DMA 缓冲。
     * probe 已得到采样率；后续 configure_tx() 只按解码器实际格式重配时钟。 */
    uint32_t preroll=i2s_rate_supported(info.sample_rate)?info.sample_rate:48000U;
    esp_err_t tx_ret=create_tx(preroll);
    if(tx_ret!=ESP_OK)return tx_ret;
    esp_audio_simple_dec_cfg_t cfg={.dec_type=info.is_flac?ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC:ESP_AUDIO_SIMPLE_DEC_TYPE_MP3};
    esp_audio_err_t err=esp_audio_simple_dec_open(&cfg,&s_decoder);
    if(err!=ESP_AUDIO_ERR_OK)return ESP_ERR_NOT_SUPPORTED;
    atomic_store(&s_decoder_open,true);
    return ESP_OK;
}
static esp_err_t read_input(void)
{
    if(s_input_eof)return ESP_OK;
    /* 等锁时间单独记账：区分“卡上读得慢”和“拿不到锁”。 */
    TickType_t lock_start=xTaskGetTickCount();
    bool locked=sd_card_io_lock(pdMS_TO_TICKS(AUDIO_SD_LOCK_MS));
    record_max(&s_lock_max,lock_start);
    if(!locked) {++s_lock_timeouts;return ESP_ERR_TIMEOUT;}
    esp_err_t ret=ESP_OK;
    if(!card_current())ret=ESP_ERR_INVALID_STATE;
    if(ret==ESP_OK && !s_file) {
        /* 普通暂停/关机失败恢复后，从已读取的64位文件偏移接续；解码器和
         * 未消费的压缩数据保留，不近似跳转MP3帧或丢失FLAC状态。 */
        music_item_t item;char path[MUSIC_PATH_MAX];
        ret=music_library_get_item(s_current.index,&item);
        if(ret==ESP_OK)ret=music_library_make_path(&item,item.audio,path,sizeof(path));
        if(ret==ESP_OK) {
            s_file=fopen(path,"rb");
            if(!s_file)ret=ESP_FAIL;
            else setvbuf(s_file,NULL,_IONBF,0);
        }
    }
    if(ret==ESP_OK) {
        if(s_raw.len)memmove(s_input,s_raw.buffer,s_raw.len);
        if(s_flac_prefix) {
            if(s_raw.len+sizeof(s_flac_header)>INPUT_BYTES) {sd_card_io_unlock();return ESP_ERR_INVALID_SIZE;}
            memcpy(s_input+s_raw.len,s_flac_header,sizeof(s_flac_header));
            s_raw.len+=sizeof(s_flac_header);s_flac_prefix=false;
        }
        /* ID3/FLAC帧通常不在扇区边界；直接读到parser的非对齐PSRAM会触发
         * v5.5.4 sdmmc_read_sectors()逐扇区临时DMA中转。物理位置向下对齐，
         * 一次读READ_BYTES(32KiB)到64字节对齐的内部DMA块，再复制逻辑音频范围。
         * 重读的扇区头最多511字节；尾标签和扇区补齐数据绝不交给解码器。
         * parser输入固定32KiB，staging固定32KiB，大文件不增加内存占用。 */
        while(s_raw.len<INPUT_BYTES && s_file_offset<s_file_size) {
            /* 保留本次没有用完的staging尾部，避免32KiB输入只差几字节时
             * 又读取整个16KiB，也避免下轮重读这些已经取到的扇区。 */
            if(!s_read_size || s_file_offset<s_read_base ||
               s_file_offset-s_read_base>=s_read_size) {
                uint64_t base=s_file_offset&~(uint64_t)(SECTOR_BYTES-1);
                uint64_t remaining=s_file_size-base;
                size_t amount=remaining>=READ_BYTES?READ_BYTES:
                    ((size_t)remaining+SECTOR_BYTES-1)&~(size_t)(SECTOR_BYTES-1);
                if(fseeko(s_file,(off_t)base,SEEK_SET)!=0) {ret=ESP_FAIL;break;}
                ssize_t n;
                do {n=read(fileno(s_file),s_io,amount);} while(n<0 && errno==EINTR);
                if(n<=0 || (size_t)n<=s_file_offset-base) {ret=ESP_FAIL;break;}
                s_read_base=base;s_read_size=(size_t)n;
            }
            size_t skip=(size_t)(s_file_offset-s_read_base);
            size_t take=s_read_size-skip;
            if(take>INPUT_BYTES-s_raw.len)take=INPUT_BYTES-s_raw.len;
            if(take>s_file_size-s_file_offset)take=(size_t)(s_file_size-s_file_offset);
            memcpy(s_input+s_raw.len,s_io+skip,take);
            s_file_offset+=take;s_raw.len+=take;
        }
        s_input_eof=s_file_offset>=s_file_size;
        s_raw.buffer=s_input;s_raw.eos=s_input_eof;
    }
    sd_card_io_unlock();return ret;
}
static bool supported_rate(uint32_t rate)
{
    return rate==32000 || rate==44100 || rate==48000 || rate==88200 ||
           rate==96000 || rate==176400 || rate==192000;
}
/* CS43131 XTI 只接受 22.5792 或 24.576MHz 外部 MCLK。P4 I2S master 的
 * MCLK = rate * mclk_multiple，因此按采样率选择倍数，使 44.1/88.2/176.4
 * 输出 22.5792MHz，32/48/96/192 输出 24.576MHz。 */
static i2s_mclk_multiple_t i2s_mclk_multiple_for_rate(uint32_t rate)
{
    switch(rate) {
        case 32000: return I2S_MCLK_MULTIPLE_768; /* 24.576MHz */
        case 44100: return I2S_MCLK_MULTIPLE_512; /* 22.5792MHz */
        case 48000: return I2S_MCLK_MULTIPLE_512; /* 24.576MHz */
        case 88200: return I2S_MCLK_MULTIPLE_256; /* 22.5792MHz */
        case 96000: return I2S_MCLK_MULTIPLE_256; /* 24.576MHz */
        case 176400: return I2S_MCLK_MULTIPLE_128; /* 22.5792MHz */
        case 192000: return I2S_MCLK_MULTIPLE_128; /* 24.576MHz */
        default: return I2S_MCLK_MULTIPLE_256;
    }
}
/* 实验分支：P4 作为 I2S master，使用内部 PLL_160M，32-bit slot。
 * master 的 mclk=rate*mclk_multiple（按采样率选择 128/256/512/768），
 * 160MHz 可覆盖32/44.1/48/88.2/96/176.4/192kHz；不再有 slave 的
 * rate*512 上限。MCLK 同时从 GPIO46 输出给 CS43131 XTI，DAC 使用
 * 直接外部 MCLK；P4 MCLK/BCLK/WS 同源。 */
static bool i2s_rate_supported(uint32_t rate)
{
    return supported_rate(rate);
}
/* Create I2S/GDMA only when PCM is first prepared, so boot SD scanning does not
 * overlap the driver allocation. The created channel remains shared by later songs. */
static esp_err_t create_tx(uint32_t sample_rate)
{
    if(!i2s_rate_supported(sample_rate)) {
        ESP_LOGW(TAG,"Unsupported I2S sample rate %luHz",(unsigned long)sample_rate);
        return ESP_ERR_NOT_SUPPORTED;
    }
    if(s_tx)return ESP_OK;
    /* 实验分支：P4 输出 BCLK/WS，CS43131 ASP 为 slave。
     * GPIO51/50 从 DAC 时钟输入改为 P4 输出；DAC 必须先写 0x40018=0x0C。
     * 麦克风模块的 PDM RX 硬件只能注册在 I2S0，因此识别到麦克风模块时
     * 播放 TX 固定使用 I2S1，预先让出 I2S0 给后续录音功能；无麦克风模块
     * 时保持原来的 I2S_NUM_AUTO 行为不变。 */
    const i2s_port_t tx_port = microphone_module_is_present() ? I2S_NUM_1 : I2S_NUM_AUTO;
    i2s_chan_config_t channel=I2S_CHANNEL_DEFAULT_CONFIG(tx_port,I2S_ROLE_MASTER);
    channel.dma_desc_num=AUDIO_DMA_COUNT;channel.dma_frame_num=AUDIO_DMA_FRAMES;
    channel.auto_clear_before_cb=false;channel.auto_clear_after_cb=false;
    esp_err_t ret=i2s_new_channel(&channel,&s_tx,NULL);
    if(ret!=ESP_OK)return ret;
    i2s_std_config_t std={
        .clk_cfg=I2S_STD_CLK_DEFAULT_CONFIG(sample_rate),
        .slot_cfg=I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT,I2S_SLOT_MODE_STEREO),
        .gpio_cfg={.mclk=AUDIO_I2S_MCLK_GPIO,.bclk=AUDIO_I2S_BCLK_GPIO,
                   .ws=AUDIO_I2S_WS_GPIO,.dout=AUDIO_I2S_DOUT_GPIO,
                   .din=I2S_GPIO_UNUSED},
    };
    std.clk_cfg.mclk_multiple=i2s_mclk_multiple_for_rate(sample_rate);
    ret=i2s_channel_init_std_mode(s_tx,&std);
    if(ret!=ESP_OK) {
        /* init_std_mode may have allocated partial DMA/mode resources. Delete the
         * channel and clear the handle so the next play request can create a clean
         * channel instead of reconfiguring a half-initialized handle. */
        i2s_del_channel(s_tx);
        s_tx=NULL;
        s_tx_rate=0;
        return ret;
    }
    i2s_event_callbacks_t callbacks={.on_sent=dma_sent};
    ret=i2s_channel_register_event_callback(s_tx,&callbacks,NULL);
    if(ret!=ESP_OK) {
        i2s_del_channel(s_tx);
        s_tx=NULL;
        s_tx_rate=0;
        return ret;
    }
    s_tx_rate=sample_rate;
    /* 新建通道先按 CS43131 引脚配置；真正启动时 local_output_start() 会
     * 根据当前耳机/扬声器模块状态调用 i2s_select_route() 切换。 */
    s_route_speaker=false;
    s_applied_key=UINT32_MAX;
    (void)speaker_amp_set(false);
    audio_pcm_set_gain(&s_pcm,32768U);
    return ESP_OK;
}
static esp_err_t configure_tx(void)
{
    if(!i2s_rate_supported(s_format.sample_rate) ||
       (s_format.bits_per_sample!=16 && s_format.bits_per_sample!=24 && s_format.bits_per_sample!=32) ||
       (s_format.channel!=1 && s_format.channel!=2)) {
        if(!i2s_rate_supported(s_format.sample_rate))
            ESP_LOGW(TAG,"Unsupported I2S sample rate %luHz",
                     (unsigned long)s_format.sample_rate);
        return ESP_ERR_NOT_SUPPORTED;
    }
    /* MAX98357A 最高 96 kHz。扬声器路由下拒绝 176.4/192 kHz WAV，不静默
     * 重采样；插入耳机后同一文件可由 CS43131 正常播放。 */
    if(speaker_route_selected() &&
       s_format.sample_rate>SPEAKER_MODULE_MAX_SAMPLE_RATE_HZ) {
        ESP_LOGW(TAG,"Speaker module max %uHz; %luHz requires headphones",
                 (unsigned)SPEAKER_MODULE_MAX_SAMPLE_RATE_HZ,
                 (unsigned long)s_format.sample_rate);
        return ESP_ERR_NOT_SUPPORTED;
    }
    esp_err_t ret=create_tx(s_format.sample_rate);
    if(ret!=ESP_OK)return ret;
    if(s_tx_rate!=s_format.sample_rate) {
        i2s_std_clk_config_t clock=I2S_STD_CLK_DEFAULT_CONFIG(s_format.sample_rate);
        clock.mclk_multiple=i2s_mclk_multiple_for_rate(s_format.sample_rate);
        ret=i2s_channel_reconfig_std_clock(s_tx,&clock);
        if(ret!=ESP_OK)return ret;
        s_tx_rate=s_format.sample_rate;
    }
    ESP_LOGI(TAG,"PCM %luHz %ubit %uch ->32bit stereo, P4 I2S master/CS43131 slave, MCLK GPIO%d",
        (unsigned long)s_format.sample_rate,s_format.bits_per_sample,s_format.channel,
        AUDIO_I2S_MCLK_GPIO);
    return ESP_OK;
}
/* 保留通道也保留了DMA存储。每次启动先用静音覆盖全部8块，避免上一首
 * 残留样本在新的DMA回调补齐前发出；不能直接清空含待解码数据的s_input。
 * s_io仅为同步读取的staging，此处无SD读取正在进行，可借用其前2048字节。 */
static esp_err_t clear_dma(void)
{
    if(s_dma_primed)return ESP_OK;
    const size_t block=AUDIO_DMA_FRAMES*8U;
    s_read_size=0; /* 下面借用staging，物理文件偏移仍保留，之后可重新读取。 */
    memset(s_io,0,block);
    for(unsigned i=0;i<AUDIO_DMA_COUNT;++i) {
        size_t loaded=0;
        esp_err_t ret=i2s_channel_preload_data(s_tx,s_io,block,&loaded);
        if(ret!=ESP_OK)return ret;
        if(loaded!=block)return ESP_ERR_INVALID_SIZE;
    }
    s_dma_primed=true;
    return ESP_OK;
}
/* 返回某条本地路由占用的 I2S GPIO 列表（speaker=true 为 MAX98357A 的
 * IO27/28/29，false 为 CS43131 的 GPIO46/51/50/49）。 */
static const gpio_num_t *route_gpio_list(bool speaker,size_t *count)
{
    static const gpio_num_t speaker_pins[]={
        (gpio_num_t)SPEAKER_MODULE_I2S_DOUT_GPIO,
        (gpio_num_t)SPEAKER_MODULE_I2S_BCLK_GPIO,
        (gpio_num_t)SPEAKER_MODULE_I2S_LRCLK_GPIO,
    };
    static const gpio_num_t dac_pins[]={
        (gpio_num_t)AUDIO_I2S_MCLK_GPIO,
        (gpio_num_t)AUDIO_I2S_BCLK_GPIO,
        (gpio_num_t)AUDIO_I2S_WS_GPIO,
        (gpio_num_t)AUDIO_I2S_DOUT_GPIO,
    };
    if(speaker) {
        *count=sizeof(speaker_pins)/sizeof(speaker_pins[0]);
        return speaker_pins;
    }
    *count=sizeof(dac_pins)/sizeof(dac_pins[0]);
    return dac_pins;
}
/* 新路由引脚在交给 I2S 驱动前清除内部上下拉：上一轮路由释放时
 * gpio_reset_pin() 会遗留内部上拉，若不清除，I2S 推挽输出低电平时
 * 会通过上拉持续耗电，也影响边沿。 */
static void prepare_i2s_route_gpios(bool speaker)
{
    size_t count=0;
    const gpio_num_t *pins=route_gpio_list(speaker,&count);
    for(size_t i=0;i<count;++i) {
        (void)gpio_pullup_dis(pins[i]);
        (void)gpio_pulldown_dis(pins[i]);
    }
}
/* ESP-IDF 5.5.4 的 i2s_channel_reconfig_std_gpio() 只通过 esp_gpio_revoke()
 * 归还旧引脚的占用标记，不会清除旧引脚的 GPIO 矩阵输出选择，也不会关闭
 * 输出驱动。若切换路由后只绑定新引脚，旧引脚仍会继续输出同一个 I2S 信号：
 * 从 MAX98357A 切到耳机时，IO27/28/29 仍以 CS43131 路由的 BCLK/WS/DOUT
 * 驱动功放，表现为扬声器与耳机同时出声，且扬声器拿到的是不受 CS43131
 * 音量控制的 PCM；反向切换时 GPIO46/51/50/49 也会残留 MCLK/数据。
 * 这里在重配成功后显式断开旧路由引脚：先把输出矩阵切到简单 GPIO 断开
 * 外设信号，再用 gpio_reset_pin() 关闭输出驱动、选择 GPIO 功能并释放
 * 占用位（内部上拉保留为静态高，避免输入浮空）。此时 I2S 尚未 enable，
 * MAX98357A 没有 BCLK 自动进入 standby，CS43131 也不再收到时钟/数据。 */
static void release_i2s_route_gpios(bool old_speaker)
{
    size_t count=0;
    const gpio_num_t *pins=route_gpio_list(old_speaker,&count);
    for(size_t i=0;i<count;++i) {
        esp_rom_gpio_connect_out_signal((uint32_t)pins[i],SIG_GPIO_OUT_IDX,false,false);
        (void)gpio_reset_pin(pins[i]);
    }
}
/* 切换 s_tx 的 GPIO 路由（仅在通道 READY/未 enable 时调用，即已 disable）。
 * 两种本地输出复用同一 TX channel 和 DMA，不新增内部 DMA 分配；CS43131
 * 路径需要 GPIO46 输出 MCLK，MAX98357A 路径不需要 MCLK。 */
static esp_err_t i2s_select_route(bool speaker)
{
    if(!s_tx)return ESP_ERR_INVALID_STATE;
    if(s_route_speaker==speaker)return ESP_OK;
    if(s_tx_on)return ESP_ERR_INVALID_STATE;
    i2s_std_gpio_config_t gpio={0};
    if(speaker) {
        gpio.mclk=I2S_GPIO_UNUSED;
        gpio.bclk=(gpio_num_t)SPEAKER_MODULE_I2S_BCLK_GPIO;
        gpio.ws=(gpio_num_t)SPEAKER_MODULE_I2S_LRCLK_GPIO;
        gpio.dout=(gpio_num_t)SPEAKER_MODULE_I2S_DOUT_GPIO;
        gpio.din=I2S_GPIO_UNUSED;
        /* 切到扬声器前先保持数字增益 0，直到新路由的 DMA 静音预载完成、
         * local_volume_apply() 再应用用户音量；组合模块无 SD_MODE GPIO。 */
        (void)speaker_amp_set(false);
        audio_pcm_set_gain(&s_pcm,0);
    } else {
        gpio.mclk=AUDIO_I2S_MCLK_GPIO;
        gpio.bclk=AUDIO_I2S_BCLK_GPIO;
        gpio.ws=AUDIO_I2S_WS_GPIO;
        gpio.dout=AUDIO_I2S_DOUT_GPIO;
        gpio.din=I2S_GPIO_UNUSED;
        (void)speaker_amp_set(false);
        audio_pcm_set_gain(&s_pcm,32768U);
    }
    prepare_i2s_route_gpios(speaker);
    const bool old_speaker=s_route_speaker;
    esp_err_t ret=i2s_channel_reconfig_std_gpio(s_tx,&gpio);
    if(ret!=ESP_OK) {
        ESP_LOGE(TAG,"I2S GPIO route -> %s failed: %s",
                 speaker?"MAX98357A":"CS43131",esp_err_to_name(ret));
        return ret;
    }
    release_i2s_route_gpios(old_speaker);
    s_route_speaker=speaker;
    s_applied_key=UINT32_MAX;
    ESP_LOGI(TAG,"I2S route -> %s",speaker?
             "MAX98357A speaker (DOUT=IO27 BCLK=IO28 LRCLK=IO29)" :
             "CS43131 (MCLK=GPIO46 BCLK=GPIO51 WS=GPIO50 DOUT=GPIO49)");
    return ESP_OK;
}
/* 启动本地 TX（音乐/视频/USB声卡共用）：
 * 1) 按当前耳机/扬声器模块状态选择路由并切换 GPIO（通道此时已 disable）；
 * 2) 预载 8 块静音 DMA、enable I2S；
 * 3) CS43131：先让 I2S 输出 MCLK 再 prepare/start_hp；MAX98357A：组合模块
 *    SD_MODE 固定常使能，只需数字增益，由调用方在确认启动有效后
 *    local_volume_apply()。
 * 成功时 s_tx_on=true，*speaker_out 标记本次路由；调用方负责 feed/音量。 */
static esp_err_t local_output_start(uint32_t rate,bool *speaker_out)
{
    const bool speaker=speaker_route_selected();
    if(speaker_out)*speaker_out=speaker;
    if(speaker && rate>SPEAKER_MODULE_MAX_SAMPLE_RATE_HZ) {
        ESP_LOGW(TAG,"Speaker module max %uHz; %luHz requires headphones",
                 (unsigned)SPEAKER_MODULE_MAX_SAMPLE_RATE_HZ,(unsigned long)rate);
        return ESP_ERR_NOT_SUPPORTED;
    }
    esp_err_t ret=i2s_select_route(speaker);
    if(ret!=ESP_OK)return ret;
    if(speaker)audio_pcm_set_gain(&s_pcm,0); /* 功放/静音先保持，应用音量时再开 */
    ret=clear_dma();
    if(ret==ESP_OK)ret=i2s_channel_enable(s_tx);
    if(ret!=ESP_OK)return ret;
    s_dma_primed=false; /* enable之后，disable会重置SDK的preload游标。 */
    s_tx_on=true;
    s_applied_key=UINT32_MAX;
    if(!speaker) {
        /* P4 MCLK 是 DAC 唯一时钟：必须先启动 I2S（MCLK/BCLK/WS 有效）
         * 并完成静音预载，再让 DAC 从 RCO 切到外部 MCLK。 */
        ret=cs43131_prepare(rate);
        if(ret==ESP_OK)ret=cs43131_start_hp();
        if(ret!=ESP_OK) {
            cs43131_abort();s_dac_ready=false;
            i2s_channel_disable(s_tx);s_tx_on=false;
            s_applied_key=UINT32_MAX;
            return ret;
        }
    }
    return ESP_OK;
}
static esp_err_t start_tx(void)
{
    command_t latest=command();
    if(latest.serial!=s_current.serial || !latest.play)return ESP_OK;
    atomic_store(&s_active,true);
    bool speaker=false;
    esp_err_t ret=local_output_start(s_format.sample_rate,&speaker);
    latest=command();
    if(ret==ESP_OK && (latest.serial!=s_current.serial || !latest.play)) {stop_tx();return ESP_OK;}
    if(ret==ESP_OK) {
        atomic_store_explicit(&s_pcm.feed,true,memory_order_release);
        ret=local_volume_apply();
    }
    if(ret!=ESP_OK) {
        /* 仅 CS43131 路径需要 abort；扬声器路径没有 I2C 状态可复位。 */
        if(!speaker) {cs43131_abort();s_dac_ready=false;}
        if(s_tx_on) {
            if(s_route_speaker) {(void)speaker_amp_set(false);audio_pcm_set_gain(&s_pcm,0);}
            i2s_channel_disable(s_tx);s_tx_on=false;
        }
        s_applied_key=UINT32_MAX;
        atomic_store(&s_active,false);return ret;
    }
    portENTER_CRITICAL(&s_cmd_mux);
    if(s_cmd.serial==s_current.serial && s_cmd.play)atomic_store(&s_playing,true);
    portEXIT_CRITICAL(&s_cmd_mux);
    reset_diagnostics();
    return ESP_OK;
}
/* 解码结果一旦可用就交给 ring，避免慢解码返回后先绕回 I2C/日志/UI
 * 轮询一圈。未放入的尾部继续保存在有上限的 PSRAM 输出块，绝不整曲缓存。 */
static size_t push_decoded(void)
{
    size_t frame_bytes=s_format.channel*(s_format.bits_per_sample/8);
    size_t frames=(s_pcm_bytes-s_pcm_offset)/frame_bytes;
    const uint8_t *source=s_output+s_pcm_offset;
    TickType_t before=xTaskGetTickCount();
    size_t pushed=audio_pcm_push(&s_pcm,source,frames,
                                 s_format.bits_per_sample,s_format.channel);
    s_push_ticks+=record_max(&s_push_max,before);
    /* 仅蓝牙已连接时复制一份到重采样/发送缓冲；本机 I2S ring 仍是
     * 主路径，蓝牙拥塞不会反压或改变解码节奏。 */
    if(pushed && bt_audio_is_connected())
        bt_stream_write(source,pushed,s_format.bits_per_sample,
                        s_format.channel,s_format.sample_rate);
    s_pcm_offset+=pushed*frame_bytes;
    return pushed;
}
/* WAV 直通：s_input 中是 data chunk 的原始 PCM。保留不足一帧的尾部，
 * ring 满时返回 progress=false 让主循环等待 DMA，不丢样本。 */
static esp_err_t wav_decode_step(bool *progress)
{
    *progress=false;
    if(!s_format_ready)return ESP_ERR_INVALID_RESPONSE;
    size_t frame_bytes=s_format.channel*(s_format.bits_per_sample/8);
    if(s_decode_eof) {
        if(audio_pcm_drained(&s_pcm)) {
            stop_tx();update_position();
            portENTER_CRITICAL(&s_cmd_mux);
            if(s_cmd.serial==s_current.serial && s_cmd.play) {
                s_cmd.play=false;atomic_store(&s_finished,true);
                atomic_store(&s_duration,(uint32_t)(s_sent_total/s_format.sample_rate));
            }
            portEXIT_CRITICAL(&s_cmd_mux);
            *progress=true;
        }
        return ESP_OK;
    }
    /* 24-bit 立体声一帧 6 字节，32 KiB 读取边界可能只剩 2 字节；
     * 必须继续 read_input 补齐整帧，不能把残余当成 EOF/错误。 */
    if(s_raw.len<frame_bytes && !s_input_eof) {
        TickType_t before=xTaskGetTickCount();
        esp_err_t r=read_input();s_read_ticks+=record_max(&s_read_max,before);
        if(r!=ESP_OK)return r;
    }
    size_t frames=s_raw.len/frame_bytes;
    if(frames) {
        size_t pushed=audio_pcm_push(&s_pcm,s_raw.buffer,frames,
                                     s_format.bits_per_sample,s_format.channel);
        if(pushed) {
            if(bt_audio_is_connected())
                bt_stream_write(s_raw.buffer,pushed,s_format.bits_per_sample,
                                s_format.channel,s_format.sample_rate);
            s_decoded_frames+=pushed;
            size_t bytes=pushed*frame_bytes;
            s_raw.buffer+=bytes;s_raw.len-=bytes;
            *progress=true;
        }
    }
    if(s_input_eof && s_raw.len<frame_bytes) {
        s_decode_eof=true;*progress=true;return ESP_OK;
    }
    if(!*progress) {
        /* ring 满且仍有完整帧：保留 s_raw，等 DMA 后再推，不能提前 EOF。 */
        if(frames) return ESP_OK;
        if(s_input_eof) {s_decode_eof=true;return ESP_OK;}
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}
static esp_err_t decode_step(bool *progress)
{
    *progress=false;
    if(s_wav)return wav_decode_step(progress);
    if(s_pcm_offset<s_pcm_bytes) {
        *progress=push_decoded()!=0;
        return ESP_OK;
    }
    /* 带eos=true的最后输入交给parser，全部消费且输出送入ring后再结束。 */
    if(!s_raw.len && s_input_eof)s_decode_eof=true;
    if(s_decode_eof) {
        if(!s_format_ready)return ESP_ERR_INVALID_RESPONSE;
        if(audio_pcm_drained(&s_pcm)) {
            stop_tx();update_position();
            portENTER_CRITICAL(&s_cmd_mux);
            if(s_cmd.serial==s_current.serial && s_cmd.play) {
                s_cmd.play=false;atomic_store(&s_finished,true);
                atomic_store(&s_duration,(uint32_t)(s_sent_total/s_format.sample_rate));
            }
            portEXIT_CRITICAL(&s_cmd_mux);
        }
        return ESP_OK;
    }
    if(!s_raw.len && !s_input_eof) {
        TickType_t before=xTaskGetTickCount();
        esp_err_t r=read_input();s_read_ticks+=record_max(&s_read_max,before);
        if(r!=ESP_OK)return r;
    }
    s_raw.consumed=0;
    esp_audio_simple_dec_out_t out={.buffer=s_output,.len=s_output_capacity};
    TickType_t before=xTaskGetTickCount();
    esp_audio_err_t err=esp_audio_simple_dec_process(s_decoder,&s_raw,&out);
    TickType_t elapsed=xTaskGetTickCount()-before;
    s_decode_ticks+=elapsed;
    bool peak=elapsed>=s_decode_max;
    if(peak) {s_decode_max=elapsed;s_decode_peak_frames=0;}
    if(err==ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
        if(out.needed_size<=s_output_capacity || out.needed_size>OUTPUT_MAX_BYTES)return ESP_ERR_INVALID_SIZE;
        uint8_t *grown=heap_caps_realloc(s_output,out.needed_size,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
        if(!grown)return ESP_ERR_NO_MEM;
        s_output=grown;s_output_capacity=out.needed_size;*progress=true;return ESP_OK;
    }
    if(err!=ESP_AUDIO_ERR_OK)return ESP_FAIL;
    if(s_raw.consumed>s_raw.len || out.decoded_size>s_output_capacity)return ESP_ERR_INVALID_RESPONSE;
    s_raw.buffer+=s_raw.consumed;s_raw.len-=s_raw.consumed;
    if(out.decoded_size) {
        esp_audio_simple_dec_info_t format={0};
        if(esp_audio_simple_dec_get_info(s_decoder,&format)!=ESP_AUDIO_ERR_OK)return ESP_FAIL;
        if(!s_format_ready) {
            s_format=format;esp_err_t r=configure_tx();if(r!=ESP_OK)return r;
            s_format_ready=true;
        } else if(format.sample_rate!=s_format.sample_rate || format.channel!=s_format.channel ||
                  format.bits_per_sample!=s_format.bits_per_sample)return ESP_ERR_NOT_SUPPORTED;
        if(out.decoded_size%(s_format.channel*(s_format.bits_per_sample/8)))return ESP_ERR_INVALID_SIZE;
        size_t frames=out.decoded_size/(s_format.channel*(s_format.bits_per_sample/8));
        s_decoded_frames+=frames;
        if(peak)s_decode_peak_frames=frames;
        s_pcm_bytes=out.decoded_size;s_pcm_offset=0;
        push_decoded();
    }
    *progress=s_raw.consumed||out.decoded_size;
    if(!*progress) {
        if(s_input_eof && !s_raw.len) {s_decode_eof=true;return ESP_OK;}
        if(!s_input_eof && s_raw.len<INPUT_BYTES) {
            before=xTaskGetTickCount();
            esp_err_t r=read_input();s_read_ticks+=record_max(&s_read_max,before);return r;
        }
        return ESP_ERR_INVALID_RESPONSE; /* malformed data must not busy-loop */
    }
    return ESP_OK;
}
static void fail_current(esp_err_t ret,command_t failed)
{
    ESP_LOGE(TAG,"Playback failed: %s (index=%lu)",esp_err_to_name(ret),(unsigned long)s_current.index);
    close_session();
    portENTER_CRITICAL(&s_cmd_mux);
    /* SD/I2C/静音停止期间仍可收到同一首歌的新播放操作。只撤销产生该
     * 错误的请求版本，不丢弃用户在阻塞期间新提交的播放/暂停意图。 */
    if(s_cmd.serial==s_current.serial && s_cmd.request==failed.request)s_cmd.play=false;
    portEXIT_CRITICAL(&s_cmd_mux);
}

/* 2026-11-14：移除 I2S DMA NO_MEM 的 250ms×20 自动重试/回退机制。
 * 该机制会在 staging 增大到 32KiB 后掩盖真实的 DMA 分配失败，让测试无法
 * 判断是暂时碎片还是持久不足。现在首次播放/切歌遇到 NO_MEM 会直接走
 * fail_current，打印 ESP_ERR_NO_MEM 并关闭会话；需要重试时由用户重新点
 * 播放，便于配合串口日志判断 MALLOC_CAP_DMA 余量。 */
static void poll_headphone(void)
{
    TickType_t now=xTaskGetTickCount();
    TickType_t elapsed=now-s_poll_at;
    if(elapsed<pdMS_TO_TICKS(20) || (elapsed<pdMS_TO_TICKS(100) && gpio_get_level(IRQ_GPIO)))return;
    s_poll_at=now;bool plugged;
    command_t polled=command();
    TickType_t before=xTaskGetTickCount();
    esp_err_t ret=cs43131_poll(&plugged);record_max(&s_poll_max,before);
    if(ret==ESP_OK) {
        if(plugged!=s_hp) {
            bool unplugged=s_hp && !plugged;
            s_hp=plugged;s_hp_dirty=true;
            /* 只响应成功读取后的“已插入 -> 已拔出”，初次检测为未插入
             * 不算拔出事件。复用明确暂停请求，撤销正在播放或等待准备的
             * 意图；本轮 output_step 随后走原暂停路径，保留解码器/进度。
             * 必须在 LVGL 锁外处理，界面繁忙不能推迟暂停。插入只更新
             * 状态栏，绝不恢复播放，也不唤醒屏幕或展开任何控件。 */
            if(unplugged) {
                if(bt_audio_is_connected()) {
                    /* 蓝牙优先于耳机：拔出只更新状态栏，暂停/恢复本机
                     * DAC 交给蓝牙连接状态；A2DP 继续输出。 */
                    ESP_LOGI(TAG,"Headphone removed; Bluetooth output continues");
                } else if(video_command().active) {
                    /* 视频音轨同样遵守拔出暂停；视频 worker 通过
                     * audio_output_video_play_requested() 同步界面状态。 */
                    portENTER_CRITICAL(&s_cmd_mux);
                    s_video_cmd.play=false;
                    portEXIT_CRITICAL(&s_cmd_mux);
                    notify();
                    ESP_LOGI(TAG,"Headphone removed; video audio paused");
                } else {
                    audio_output_set_playing(false);
                    ESP_LOGI(TAG,"Headphone removed; playback paused");
                }
            }
        }
    } else if(s_tx_on)fail_current(ret,polled);
    /* UI只是状态观察者：锁忙时延后发布；不在锁内读I2C或调整布局。 */
    if(s_hp_dirty && lvgl_port_lock(1)) {
        ui_get_device_state()->headphone_inserted=s_hp;
        s_hp_dirty=false;lvgl_port_unlock();
    }
}
/* ------------------------------------------------------------------ */
/* 视频 PCM 模式：生产者是视频 worker，音频 worker 只负责 I2S/DAC/音量、
 * TX 启停和 ring 复位。音乐命令在视频会话期间被忽略；进入前 video_player
 * 已暂停音乐并等待其文件关闭。 */

static esp_err_t start_video_tx(void)
{
    bool speaker=false;
    esp_err_t ret=local_output_start(s_format.sample_rate,&speaker);
    if(ret==ESP_OK) {
        atomic_store_explicit(&s_pcm.feed,true,memory_order_release);
        ret=local_volume_apply();
    }
    if(ret!=ESP_OK) {
        if(!speaker) {cs43131_abort();s_dac_ready=false;}
        if(s_tx_on) {
            if(s_route_speaker) {(void)speaker_amp_set(false);audio_pcm_set_gain(&s_pcm,0);}
            i2s_channel_disable(s_tx);s_tx_on=false;
        }
        s_applied_key=UINT32_MAX;
        atomic_store(&s_active,false);
        return ret;
    }
    atomic_store(&s_active,true);
    ESP_LOGI(TAG,"Video PCM started: %luHz %ubit %uch, local output=%s",
        (unsigned long)s_format.sample_rate,s_format.bits_per_sample,s_format.channel,
        speaker?"MAX98357A":"CS43131");
    return ESP_OK;
}

static void video_step(const video_command_t *v)
{
    if(v->serial!=s_video_serial) {
        /* open/close：整个拆除过程都按视频会话处理，stop_tx 不得改写音乐进度。 */
        s_video_serial=v->serial;
        s_video_worker_active=true;
        if(s_tx_on)stop_tx();
        if(session_open_now()||s_file)close_session();
        else {audio_pcm_reset(&s_pcm,s_ring);s_sent_total=0;s_last_sent=0;}
        atomic_store(&s_video_started,false);
        atomic_store(&s_video_eof_req,false);
        atomic_store(&s_video_failed,false);
        if(v->active) {
            /* 新建视频/USB声卡会话时先刷新耳机状态，configure_tx() 才能
             * 正确判断是否走扬声器路由并执行 96 kHz 上限检查。 */
            if(s_dac_ready) poll_headphone();
            memset(&s_format,0,sizeof(s_format));
            s_format.sample_rate=v->rate;
            s_format.channel=v->channels;
            s_format.bits_per_sample=v->bits;
            s_applied_key=UINT32_MAX;
            esp_err_t ret=configure_tx();
            if(ret!=ESP_OK) {
                atomic_store(&s_video_failed,true);
                ESP_LOGW(TAG,"Video PCM unsupported: %s (DMA free %u B)",esp_err_to_name(ret),
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA));
            } else {
                atomic_store(&s_video_rate_pub,v->rate);
                atomic_store(&s_video_frame_bytes_pub,(unsigned)v->channels*(v->bits/8));
                atomic_store(&s_video_bits_pub,v->bits);
                atomic_store(&s_video_ch_pub,v->channels);
                s_video_diag_at=xTaskGetTickCount();
                reset_diagnostics();
            }
        } else {
            s_video_worker_active=false;
            atomic_store(&s_video_no_bt,false);
            memset(&s_format,0,sizeof(s_format));
        }
        atomic_store(&s_video_ack,v->serial);
        return;
    }
    if(!v->active) {
        s_video_worker_active=false;
        ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(20));
        return;
    }
    if(atomic_load(&s_video_failed)) {ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(50));return;}
    /* 拖动进度条：丢弃旧PCM并把音频时间归零，生产者在ack后从新位置重新填充。
     * 放在 DAC 就绪检查之前，初始化期间拖动也能及时得到 ack。 */
    unsigned flush=atomic_load(&s_video_flush_req);
    if(flush!=atomic_load(&s_video_flush_ack)) {
        if(s_tx_on)stop_tx();
        audio_pcm_reset(&s_pcm,s_ring);
        s_sent_total=0;s_last_sent=0;
        atomic_store(&s_video_started,false);
        atomic_store(&s_video_flush_ack,flush);
    }
    /* DAC 上电/初始化可能晚于视频进入；未就绪时不启动 TX，音频时间保持 0，
     * 视频停在首帧等待，不会出现无音频却继续播放的静音画面。 */
    if(!s_dac_ready) {
        TickType_t now=xTaskGetTickCount();
        if(pmic_axp2101_outputs_ready() && (!s_have_retry || (TickType_t)(now-s_retry_at)>=pdMS_TO_TICKS(1000))) {
            s_retry_at=now;s_have_retry=true;
            esp_err_t ret=cs43131_init();
            if(ret==ESP_OK) {s_dac_ready=true;s_hp_dirty=true;}
            else ESP_LOGW(TAG,"DAC init deferred: %s",esp_err_to_name(ret));
        }
        if(!s_dac_ready) {ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(50));return;}
    }
    if(!v->play) {
        if(s_tx_on)stop_tx();
        atomic_store(&s_video_started,false);
        ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(50));
        return;
    }
    size_t queued=audio_pcm_queued(&s_pcm);
    /* 先刷新耳机状态，保证随后的路由选择/采样率检查使用最新 s_hp。 */
    if(!s_tx_on || queued>=AUDIO_PCM_HIGH_BYTES) poll_headphone();
    /* 蓝牙连接期间本地输出静音，不切换引脚（避免打断视频主时钟）；等蓝牙
     * 断开后再一次性切到最终本地后端。非蓝牙场景下路由变化（例如扬声器
     * 播放中插入耳机）先停 TX，下一次迭代按新路由重新启动。 */
    if(s_tx_on && !bt_audio_is_connected() &&
       speaker_route_selected()!=s_route_speaker) {
        stop_tx();
        atomic_store(&s_video_started,false);
        ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(5));
        return;
    }
    /* USB声卡用 cfg.start_bytes 降低启动延迟；视频为0时保持原高水位。 */
    size_t start_bytes=v->start_bytes?v->start_bytes:AUDIO_PCM_HIGH_BYTES;
    if(!s_tx_on && queued && (queued>=start_bytes || atomic_load(&s_video_eof_req))) {
        if(start_video_tx()!=ESP_OK) {ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(50));return;}
        atomic_store(&s_video_started,true);
    }
    if(s_tx_on) (void)local_volume_apply();
    TickType_t now_diag=xTaskGetTickCount();
    if((TickType_t)(now_diag-s_video_diag_at)>=pdMS_TO_TICKS(5000)) {
        s_video_diag_at=now_diag;
        ESP_LOGI(TAG,"Video PCM: queued=%uB, sent=%lu frames, underrun=%lu frames",
            (unsigned)audio_pcm_queued(&s_pcm),
            (unsigned long)atomic_load(&s_pcm.sent),
            (unsigned long)atomic_load(&s_pcm.underrun_frames));
    }
    /* 与音乐路径相同的低水位唤醒；生产者由视频 worker 自己按需补充。 */
    if(s_tx_on && queued>=AUDIO_PCM_HIGH_BYTES)
        ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(100));
    else
        ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(5));
}

esp_err_t audio_output_video_open(const audio_output_pcm_cfg_t *cfg)
{
    bt_stream_reset();
    if(!s_task || !cfg) return ESP_ERR_INVALID_STATE;
    if(!i2s_rate_supported(cfg->sample_rate) ||
       (cfg->channels!=1 && cfg->channels!=2) ||
       (cfg->bits!=16 && cfg->bits!=24 && cfg->bits!=32))
        return ESP_ERR_NOT_SUPPORTED;
    portENTER_CRITICAL(&s_cmd_mux);
    ++s_video_cmd.serial;
    s_video_cmd.active=true;s_video_cmd.play=true;
    s_video_cmd.rate=cfg->sample_rate;
    s_video_cmd.channels=cfg->channels;
    s_video_cmd.bits=cfg->bits;
    s_video_cmd.start_bytes=cfg->start_bytes;
    s_video_cmd.no_bluetooth=cfg->no_bluetooth;
    atomic_store(&s_video_no_bt,cfg->no_bluetooth);
    uint32_t serial=s_video_cmd.serial;
    portEXIT_CRITICAL(&s_cmd_mux);
    /* s_cmd.play 已在视频进入前由调用方置 false；这里只清视频专用请求。 */
    atomic_store(&s_video_eof_req,false);
    notify();
    for(unsigned i=0;i<200;++i) {
        if(atomic_load(&s_video_ack)==serial) {
            if(atomic_load(&s_video_failed)) {audio_output_video_close();return ESP_ERR_NOT_SUPPORTED;}
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    /* 超时：撤销本次请求，不能让音频 worker 在无人使用的情况下继续占用
     * 视频模式而阻塞音乐。若期间已有新命令，保持新命令不变。 */
    portENTER_CRITICAL(&s_cmd_mux);
    if(s_video_cmd.serial==serial) {s_video_cmd.active=false;s_video_cmd.play=false;}
    portEXIT_CRITICAL(&s_cmd_mux);
    notify();
    return ESP_ERR_TIMEOUT;
}

void audio_output_video_close(void)
{
    bt_stream_reset();
    if(!s_task) return;
    portENTER_CRITICAL(&s_cmd_mux);
    if(!s_video_cmd.active) {portEXIT_CRITICAL(&s_cmd_mux);return;}
    ++s_video_cmd.serial;
    s_video_cmd.active=false;s_video_cmd.play=false;
    uint32_t serial=s_video_cmd.serial;
    portEXIT_CRITICAL(&s_cmd_mux);
    atomic_store(&s_video_eof_req,false);
    notify();
    for(unsigned i=0;i<200;++i) {
        if(atomic_load(&s_video_ack)==serial) return;
        /* 关机/Light-sleep 屏障期间 worker 不会处理命令；active/serial 已
         * 更新，屏障释放后仍会完成拆除，无需在这里等满1秒。 */
        if(atomic_load(&s_quiesce)&REQUEST_MASK) return;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

void audio_output_video_play(bool play)
{
    if(!s_task) return;
    if(!play) bt_stream_reset();
    portENTER_CRITICAL(&s_cmd_mux);
    if(!s_video_cmd.active) {portEXIT_CRITICAL(&s_cmd_mux);return;}
    s_video_cmd.play=play;
    portEXIT_CRITICAL(&s_cmd_mux);
    notify();
}

void audio_output_video_flush(void)
{
    if(!s_task || !video_command().active) return;
    uint32_t request=atomic_fetch_add(&s_video_flush_req,1)+1;
    notify();
    for(unsigned i=0;i<200;++i) {
        if(atomic_load(&s_video_flush_ack)==request) break;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    /* seek/刷新后不能让蓝牙继续播放旧位置的数据。 */
    bt_stream_reset();
}

void audio_output_video_eof(void)
{
    atomic_store(&s_video_eof_req,true);notify();
}

size_t audio_output_video_write(const void *pcm,size_t frames,uint32_t timeout_ms)
{
    if(!pcm || !frames) return 0;
    unsigned bits=atomic_load(&s_video_bits_pub);
    unsigned channels=atomic_load(&s_video_ch_pub);
    unsigned frame_bytes=atomic_load(&s_video_frame_bytes_pub);
    unsigned rate=atomic_load(&s_video_rate_pub);
    if(!frame_bytes || !video_command().active) return 0;
    TickType_t start=xTaskGetTickCount();
    size_t done=0;
    while(done<frames) {
        const uint8_t *source=(const uint8_t*)pcm+done*frame_bytes;
        size_t n=audio_pcm_push(&s_pcm,source,frames-done,bits,channels);
        if(n && !atomic_load(&s_video_no_bt) && bt_audio_is_connected() && rate)
            bt_stream_write(source,n,bits,channels,rate);
        done+=n;
        if(done==frames) break;
        if((TickType_t)(xTaskGetTickCount()-start)>=pdMS_TO_TICKS(timeout_ms)) break;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    return done;
}

size_t audio_output_pcm_queued(void)
{
    if(!video_command().active) return 0;
    return audio_pcm_queued(&s_pcm);
}

uint64_t audio_output_video_time_us(void)
{
    unsigned rate=atomic_load(&s_video_rate_pub);
    if(!rate) return 0;
    return (uint64_t)atomic_load_explicit(&s_pcm.sent,memory_order_acquire)
           *1000000ULL/rate;
}

bool audio_output_video_started(void) {return atomic_load(&s_video_started);}
bool audio_output_video_play_requested(void)
{
    video_command_t v=video_command();
    return v.active&&v.play;
}

static void output_step(void)
{
    /* 视频会话独占 I2S/DAC；关闭请求也要由 video_step 处理完再回到音乐路径。 */
    video_command_t video=video_command();
    if(video.active || s_video_worker_active || video.serial!=s_video_serial) {
        video_step(&video);
        return;
    }
    if(!s_dac_ready) {
        TickType_t now=xTaskGetTickCount();
        if(pmic_axp2101_outputs_ready() && (!s_have_retry || (TickType_t)(now-s_retry_at)>=pdMS_TO_TICKS(1000))) {
            s_retry_at=now;s_have_retry=true;
            esp_err_t ret=cs43131_init();
            if(ret==ESP_OK) {s_dac_ready=true;s_hp_dirty=true;}
            else ESP_LOGW(TAG,"DAC init deferred: %s",esp_err_to_name(ret));
        }
        if(!s_dac_ready) {ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(100));return;}
    }
    /* 低水位时优先补PCM；I2C耳机轮询等音频储备充足后再执行。
     * IRQ仍能通知任务；首次初始化和暂停时不受水位限制。 */
    if(!s_tx_on || audio_pcm_queued(&s_pcm)>=AUDIO_PCM_HIGH_BYTES)poll_headphone();
    /* 扬声器播放中插入耳机等本地路由变化：蓝牙未连接时先停止 TX，后面的
     * 启动逻辑会在同一次/下一次迭代按新路由重配 I2S 引脚并继续播放。
     * 蓝牙连接期间保持原引脚与静音输出，等断开后再切换。耳机拔出由
     * poll_headphone() 按项目约定直接暂停，不会自动切回扬声器。 */
    if(s_tx_on && !bt_audio_is_connected() &&
       speaker_route_selected()!=s_route_speaker) {
        stop_tx();
    }
    update_position();report_diagnostics();
    command_t c=command();
    if(c.serial!=s_current.serial) {
        if(!close_session()) {ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(20));return;}
        s_current=c;
        if(c.index!=UINT32_MAX) {
            esp_err_t ret=open_session(c);
            if(ret==ESP_ERR_TIMEOUT) {s_current.serial=c.serial-1;return;}
            if(ret!=ESP_OK) {
                fail_current(ret,c);return;
            }
        }
    }
    if(session_open_now() && !card_current()) {fail_current(ESP_ERR_INVALID_STATE,c);close_session();return;}
    if(c.play && !session_open_now() && c.index!=UINT32_MAX) {
        esp_err_t ret=open_session(c);
        if(ret==ESP_ERR_TIMEOUT)return;
        if(ret!=ESP_OK) {
            fail_current(ret,c);return;
        }
    }
    command_t latest=command();
    if(latest.serial!=c.serial || latest.play!=c.play)return;
    if(!c.play || !session_open_now()) {
        if(s_tx_on)stop_tx();
        if(s_file)close_file();
        ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(50));return;
    }
    if(s_decode_eof && !s_tx_on && audio_pcm_drained(&s_pcm)) {
        /* 文件自然结束后再次点击播放：重新打开同一首；不复用EOF解码器。 */
        audio_output_select(c.index,c.generation,true);return;
    }
    size_t queued=audio_pcm_queued(&s_pcm);
    /* 冷启动、切歌和暂停恢复先达到高水位，再打开DAC。短歌曲在EOF时
     * 允许不足此水位启动，不能因达不到预缓冲量永远不播放。 */
    if(!s_tx_on && queued && (queued>=AUDIO_PCM_HIGH_BYTES || s_decode_eof)) {
        esp_err_t ret=start_tx();if(ret!=ESP_OK) {fail_current(ret,c);return;}
    }
    if(s_tx_on) {
        /* 统一处理 CS43131 硬件音量 / MAX98357A Q15 数字增益及蓝牙静音。 */
        esp_err_t ret=local_volume_apply();
        if(ret!=ESP_OK) {fail_current(ret,c);return;}
    }
    /* 保留接近满队列的储备，只在满队列附近阻塞，提前由 DMA 通知唤醒。
     * 96kHz 下 32KiB 只够约 43ms，而实测一次解码可达 67ms，不能继续等到
     * 半满再补充。通知带计数，DMA/选歌/关机事件不会在检查与等待间丢失。 */
    if(s_tx_on && queued>=AUDIO_PCM_HIGH_BYTES) {
        ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(100));return;
    }
    TickType_t step_before=xTaskGetTickCount();
    bool progress;esp_err_t ret=decode_step(&progress);
    record_max(&s_step_max,step_before);
    if(ret!=ESP_OK && ret!=ESP_ERR_TIMEOUT) {
        /* 2026-11-14：不再自动重试 NO_MEM；直接报错，便于串口定位 staging
         * 32KiB 与 I2S DMA 的余量问题。用户重新点播放即可再次尝试。 */
        fail_current(ret,c);return;
    }
    if(!progress || ret==ESP_ERR_TIMEOUT)
        ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(2));

}
static void output_iteration(void)
{
    unsigned state=atomic_load(&s_quiesce);
    if(state&REQUEST_MASK) {
        if(!(state&QUIESCE_ACK)) {
            atomic_fetch_or(&s_quiesce,WORKER_BUSY);
            stop_tx();bool closed=close_file();
            atomic_fetch_and(&s_quiesce,~WORKER_BUSY);
            unsigned expected=atomic_load(&s_quiesce);
            if(closed && (expected&REQUEST_MASK))
                atomic_compare_exchange_strong(&s_quiesce,&expected,expected|QUIESCE_ACK);
        }
        ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(20));
        return;
    }
    if(state==QUIESCE_ACK) {
        atomic_compare_exchange_strong(&s_quiesce,&state,0);return;
    }
    /* 请求/ACK/BUSY共用一个CAS入口。ACK发布后不再开始任何I2C/SD/DMA，
     * 直到调用者显式解除屏障；不能用两个bool判断空闲以免双核睡眠竞态。 */
    unsigned expected=0;
    if(!atomic_compare_exchange_strong(&s_quiesce,&expected,WORKER_BUSY))return;
    output_step();
    atomic_fetch_and(&s_quiesce,~WORKER_BUSY);
}
static void output_task(void *arg)
{
    (void)arg;
    for(;;)output_iteration();
}
esp_err_t audio_output_init(void)
{
    if(s_task)return ESP_ERR_INVALID_STATE;
    esp_err_t ret=ESP_ERR_NO_MEM;
    bool hook_added=false,irq_added=false;
    s_io=heap_caps_aligned_alloc(IO_ALIGNMENT,READ_BYTES,
        MALLOC_CAP_INTERNAL|MALLOC_CAP_DMA|MALLOC_CAP_8BIT);
    s_ring=heap_caps_malloc(AUDIO_RING_BYTES,MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
    s_input=heap_caps_malloc(INPUT_BYTES,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    s_output_capacity=32*1024;
    s_output=heap_caps_malloc(s_output_capacity,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(!s_io || !s_ring || !s_input || !s_output)goto fail;
    audio_pcm_reset(&s_pcm,s_ring);
    if(audio_mp3_register()!=ESP_AUDIO_ERR_OK || esp_flac_dec_register()!=ESP_AUDIO_ERR_OK) {
        ret=ESP_ERR_NOT_SUPPORTED;goto fail;
    }
    ret=sd_card_set_audio_detach_callback(detach_file);
    if(ret!=ESP_OK)goto fail;
    hook_added=true;
    gpio_config_t irq={.pin_bit_mask=1ULL<<IRQ_GPIO,.mode=GPIO_MODE_INPUT,
        .pull_up_en=GPIO_PULLUP_ENABLE,.intr_type=GPIO_INTR_NEGEDGE};
    ret=gpio_config(&irq);if(ret!=ESP_OK)goto fail;
    ret=gpio_isr_handler_add(IRQ_GPIO,dac_irq,NULL);if(ret!=ESP_OK)goto fail;
    irq_added=true;
    if(xTaskCreatePinnedToCore(output_task,"audio_out",24576,NULL,AUDIO_TASK_PRIO,&s_task,0)!=pdPASS) {
        ret=ESP_ERR_NO_MEM;goto fail;
    }
    /* 32KiB staging 是开机分配的连续内部 DMA；记录启动时的 DMA 余量，便于
     * 与 UAC 初始化日志对照。若这里余量已经很低，或首次播放/UAC 出现
     * NO_MEM，应退回 16KiB 而不是继续增大。 */
    ESP_LOGI(TAG,"Audio staging %u KiB; internal DMA free %u B, largest %u B",
             (unsigned)(READ_BYTES/1024U),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA|MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(
                 MALLOC_CAP_DMA|MALLOC_CAP_INTERNAL));
    return ESP_OK;
fail:
    if(irq_added)gpio_isr_handler_remove(IRQ_GPIO);
    if(hook_added)sd_card_set_audio_detach_callback(NULL);
    if(s_tx) {i2s_del_channel(s_tx);s_tx=NULL;}
    heap_caps_free(s_io);heap_caps_free(s_ring);heap_caps_free(s_input);heap_caps_free(s_output);
    s_io=s_ring=s_input=s_output=NULL;return ret;
}
