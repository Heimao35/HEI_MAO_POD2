/* Real serializer/NVS integration with a reopenable, commit-aware NVS double.
 * This does not replace physical flash persistence/cut-power bench tests. */
#include <assert.h>
#include <stdio.h>
#include "../../main/player_settings.c"
static ui_device_state_t state;
static uint8_t disk[SETTINGS_MAX], pending[SETTINGS_MAX];
static size_t disk_len, pending_len;
static unsigned opens, commits, sets;
static bool opened, writable, fail_commit, corrupt_read;
static esp_err_t init_result;
ui_device_state_t *ui_get_device_state(void) { return &state; }
/* 姿态页由 UI 拥有开关意图；本测试用可变替身验证快照会读取并保存它们。 */
static bool motion_steps, motion_wake;
bool ui_motion_settings_steps_enabled(void) { return motion_steps; }
bool ui_motion_settings_wake_enabled(void) { return motion_wake; }
/* “锁屏和壁纸”页由 UI 拥有防误触意图；本测试用可变替身验证快照读写。 */
static bool anti_touch_double;
bool ui_lock_wallpaper_settings_anti_touch_enabled(void) { return anti_touch_double; }
/* 闹钟槽位由 alarm 模块维护；本测试用 RAM 替身验证 TLV 快照。 */
static alarm_slot_t alarm_double[ALARM_COUNT];
void alarm_get_all(alarm_slot_t out[ALARM_COUNT])
{
    memcpy(out, alarm_double, sizeof(alarm_double));
}
/* 配对记录由蓝牙 worker 维护；本测试用可变替身验证快照会读取/保存它。 */
static bool bt_paired_double;
static uint8_t bt_bda_double[6];
static char bt_name_double[PLAYER_SETTINGS_BT_NAME_MAX];
bool bt_audio_get_paired(uint8_t bda[6], char *name, size_t name_size)
{
    memset(bda,0,6); name[0]=0;
    if(!bt_paired_double) return false;
    memcpy(bda,bt_bda_double,6);
    size_t n=strlen(bt_name_double);
    if(n>=name_size) n=name_size-1;
    memcpy(name,bt_name_double,n); name[n]=0;
    return true;
}
/* Wi-Fi saved network double: the existing settings tests keep it absent. */
bool wifi_audio_get_saved(char *ssid, size_t ssid_size,
                          char *password, size_t pass_size)
{
    if (ssid && ssid_size) ssid[0] = 0;
    if (password && pass_size) password[0] = 0;
    return false;
}
esp_err_t nvs_flash_init(void) { return init_result; }
esp_err_t nvs_open(const char *ns,int mode,nvs_handle_t *h)
{ assert(!opened && !strcmp(ns,"player")); opened=true; writable=mode==NVS_READWRITE; *h=1; ++opens; return ESP_OK; }
void nvs_close(nvs_handle_t h) { assert(h==1 && opened); opened=false; pending_len=0; }
esp_err_t nvs_get_blob(nvs_handle_t h,const char *key,void *out,size_t *len)
{
    assert(h==1 && opened && !strcmp(key,"settings"));
    if (!disk_len) return ESP_ERR_NVS_NOT_FOUND;
    if (!out) { *len=disk_len; return ESP_OK; }
    if (*len<disk_len) return ESP_ERR_INVALID_SIZE;
    memcpy(out,disk,disk_len); *len=disk_len;
    if (corrupt_read) ((uint8_t *)out)[12]^=1;
    return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t h,const char *key,const void *data,size_t len)
{ assert(opened && writable && h==1 && !strcmp(key,"settings") && len<=SETTINGS_MAX); memcpy(pending,data,len); pending_len=len; ++sets; return ESP_OK; }
esp_err_t nvs_erase_key(nvs_handle_t h,const char *key)
{ assert(opened && writable && h==1); (void)key; return ESP_ERR_NVS_NOT_FOUND; }
esp_err_t nvs_commit(nvs_handle_t h)
{
    assert(h==1 && opened && writable); ++commits;
    if (fail_commit) return ESP_FAIL;
    memcpy(disk,pending,pending_len); disk_len=pending_len; return ESP_OK;
}
static void reboot_ram(void)
{
    s_ready=s_have_saved=false;
    s_ram=(player_settings_t){.brightness=80,.volume=50};
    s_saved=s_ram;
    memset(&state,0,sizeof(state));
}
int main(void)
{
    assert(player_settings_init()==ESP_OK && s_ready && !s_have_saved);
    player_settings_restore_ui(); assert(state.brightness==80 && state.volume==50);
    state.manual_brightness=29; state.brightness=29; state.volume=0; state.muted=true; state.auto_brightness=true;
    motion_steps=true; motion_wake=true; anti_touch_double=true;
    music_item_t item; memset(&item,0,sizeof(item)); strcpy(item.name,"中文歌曲目录"); strcpy(item.audio,"同名音频.flac");
    player_settings_set_song(&item);
    player_settings_t before,after;
    player_settings_capture(&before);
    assert(before.motion_steps && before.motion_wake && before.anti_touch);
    assert(player_settings_save(&before)==ESP_OK && commits==1 && opens>=3);
    assert(player_settings_save(&before)==ESP_OK && commits==1); /* unchanged: no flash write */
    reboot_ram(); assert(player_settings_init()==ESP_OK);
    bool steps=false,wake=false,anti=false;
    player_settings_get_motion(&steps,&wake);
    player_settings_get_anti_touch(&anti);
    assert(steps && wake && anti);
    player_settings_restore_ui(); player_settings_capture(&after);
    assert(player_settings_equal(&before,&after));
    assert(state.brightness==29 && state.volume==0 && state.muted && state.auto_brightness);
    state.brightness=95; /* Automatically changed brightness is not a saved preference. */
    player_settings_capture(&after);
    assert(after.brightness==29 && player_settings_equal(&before,&after));
    assert(player_settings_save(&after)==ESP_OK && commits==1);
    assert(state.manual_brightness==29);
    puts("PASS automatic brightness changes do not write NVS or replace manual preference");
    puts("PASS versioned UTF-8 song/settings roundtrip, commit/reopen/readback and unchanged write suppression");
    /* 姿态开关也是用户意图：任一项变化必须进入快照并触发一次新提交，
     * 重启后由 get_motion 读回，不能停留在本次运行的 RAM。 */
    motion_wake=false;
    player_settings_capture(&after);
    assert(after.motion_steps && !after.motion_wake);
    assert(!player_settings_equal(&before,&after));
    assert(player_settings_save(&after)==ESP_OK && commits==2);
    reboot_ram(); assert(player_settings_init()==ESP_OK);
    player_settings_get_motion(&steps,&wake);
    assert(steps && !wake);
    puts("PASS motion switch intent persists through the existing settings snapshot");
    after.volume=66; fail_commit=true;
    assert(player_settings_save(&after)==ESP_FAIL && s_saved.volume==0);
    fail_commit=false; assert(player_settings_save(&after)==ESP_OK);
    after.volume=67; corrupt_read=true;
    assert(player_settings_save(&after)!=ESP_OK && s_saved.volume==66);
    corrupt_read=false; assert(player_settings_save(&after)==ESP_OK);
    puts("PASS failed commit/readback never marked saved; subsequent retry succeeds");
    uint8_t encoded[SETTINGS_MAX]; size_t len=encode(&before,encoded);
    for (size_t n=0;n<len;++n) assert(decode(encoded,n,&after)!=ESP_OK);
    encoded[len-1]^=1; assert(decode(encoded,len,&after)==ESP_ERR_INVALID_RESPONSE);
    encoded[len-1]^=1;
    size_t extra=add_field(encoded,len,90,"xyz",3);
    put16(encoded+6,extra); put32(encoded+8,crc32(encoded+12,extra-12));
    assert(decode(encoded,extra,&after)==ESP_OK && player_settings_equal(&before,&after));
    len=encode(&before,encoded); encoded[15]=101; /* field 1: brightness */
    put32(encoded+8,crc32(encoded+12,len-12)); assert(decode(encoded,len,&after)==ESP_ERR_INVALID_ARG);
    len=encode(&before,encoded); extra=add_field(encoded,len,1,"x",1);
    put16(encoded+6,extra); put32(encoded+8,crc32(encoded+12,extra-12));
    assert(decode(encoded,extra,&after)==ESP_ERR_INVALID_RESPONSE);
    puts("PASS truncation/CRC/range/duplicate rejection and unknown TLV extension handling");
    /* 新增姿态字段只接受单字节 0/1；长度和取值都必须显式拒绝。 */
    len=encode(&before,encoded);
    size_t field7=SETTINGS_HEADER;
    while (field7+3<=len && encoded[field7]!=7) field7+=3U+get16(encoded+field7+1);
    assert(field7+4<=len && encoded[field7]==7 && get16(encoded+field7+1)==1);
    encoded[field7+3]=2;
    put32(encoded+8,crc32(encoded+12,len-12));
    assert(decode(encoded,len,&after)==ESP_ERR_INVALID_ARG);
    len=encode(&before,encoded);
    /* 把字段 7 的长度改成 2 并插入一个字节，解析必须按长度拒绝。 */
    put16(encoded+field7+1,2);
    memmove(encoded+field7+4,encoded+field7+3,len-(field7+3));
    encoded[field7+3]=0; ++len;
    put16(encoded+6,len); put32(encoded+8,crc32(encoded+12,len-12));
    assert(decode(encoded,len,&after)==ESP_ERR_INVALID_SIZE);
    /* 旧版快照没有 7/8/11 字段：解码必须成功，姿态开关默认关闭，
     * 防误触默认关闭（升级前熄屏触摸仍可唤醒）。字段 7/8/11 各占
     * 4 字节，因此从尾部去掉 12 字节模拟旧固件写出的快照。 */
    len=encode(&before,encoded)-12;
    after.motion_steps=after.motion_wake=true; after.anti_touch=true;
    put16(encoded+6,len); put32(encoded+8,crc32(encoded+12,len-12));
    assert(decode(encoded,len,&after)==ESP_OK &&
           !after.motion_steps && !after.motion_wake && !after.anti_touch);
    puts("PASS motion/anti-touch TLV fields reject bad values/lengths and default off in older blobs");
    /* 防误触字段 11 与姿态字段同样只接受单字节 0/1。 */
    len=encode(&before,encoded);
    size_t field11=SETTINGS_HEADER;
    while (field11+3<=len && encoded[field11]!=11)
        field11+=3U+get16(encoded+field11+1);
    assert(field11+4<=len && encoded[field11]==11 && get16(encoded+field11+1)==1);
    encoded[field11+3]=2;
    put32(encoded+8,crc32(encoded+12,len-12));
    assert(decode(encoded,len,&after)==ESP_ERR_INVALID_ARG);
    len=encode(&before,encoded);
    put16(encoded+field11+1,2);
    memmove(encoded+field11+4,encoded+field11+3,len-(field11+3));
    encoded[field11+3]=1; ++len;
    put16(encoded+6,len); put32(encoded+8,crc32(encoded+12,len-12));
    assert(decode(encoded,len,&after)==ESP_ERR_INVALID_SIZE);
    disk_len=encode(&before,disk); put16(disk+4,2); reboot_ram();
    assert(player_settings_init()==ESP_ERR_NOT_SUPPORTED && !s_ready);
    unsigned written=sets;
    assert(player_settings_save(&before)==ESP_ERR_INVALID_STATE && sets==written && get16(disk+4)==2);
    reboot_ram(); init_result=ESP_FAIL;
    assert(player_settings_init()==ESP_FAIL && !s_ready && sets==written);
    puts("PASS unsupported versions/init failures preserve NVS and disable writes; no erase API exists in double");

    /* 蓝牙配对记录：连接成功后的 BDA/名称必须进入同一快照并在重启后读回，
     * 供 bt_audio 在下次打开蓝牙时自动重连。 */
    init_result=ESP_OK;
    player_settings_t seed=before;
    bt_paired_double=false;
    disk_len=encode(&seed,disk);
    reboot_ram(); assert(player_settings_init()==ESP_OK && s_ready);
    bt_paired_double=true;
    const uint8_t pair_bda[6]={0x11,0x22,0x33,0x44,0x55,0x66};
    memcpy(bt_bda_double,pair_bda,6);
    memset(bt_name_double,0,sizeof(bt_name_double));
    strcpy(bt_name_double,"客厅音箱");
    player_settings_capture(&after);
    assert(after.bt_paired && !memcmp(after.bt_paired_bda,pair_bda,6) &&
           !strcmp(after.bt_paired_name,"客厅音箱"));
    assert(player_settings_save(&after)==ESP_OK);
    reboot_ram(); assert(player_settings_init()==ESP_OK);
    bool pair_valid=false; uint8_t pair_read[6]; char pair_name[PLAYER_SETTINGS_BT_NAME_MAX];
    player_settings_get_bluetooth(&pair_valid,pair_read,pair_name,sizeof(pair_name));
    assert(pair_valid && !memcmp(pair_read,pair_bda,6) && !strcmp(pair_name,"客厅音箱"));
    puts("PASS Bluetooth pairing record round-trips through the settings TLV/NVS snapshot");

    /* 阅读进度：key+页码+总页数写入同一快照，重启后按 key 读回；
     * 超出 16 本按 LRU 淘汰，损坏的页码/重复 key 必须拒绝。 */
    player_settings_t progress;
    player_settings_set_ebook_progress(0x1111222233334444ULL, 3, 10);
    player_settings_set_ebook_progress(0x5555666677778888ULL, 1, 5);
    player_settings_capture(&progress);
    assert(player_settings_save(&progress)==ESP_OK);
    reboot_ram(); assert(player_settings_init()==ESP_OK);
    uint32_t page=0,pages=0;
    assert(player_settings_get_ebook_progress(0x1111222233334444ULL,&page,&pages) &&
           page==3 && pages==10);
    assert(player_settings_get_ebook_progress(0x5555666677778888ULL,&page,&pages) &&
           page==1 && pages==5);
    assert(!player_settings_get_ebook_progress(0x9999ULL,&page,&pages));
    for (unsigned i=0;i<20;++i)
        player_settings_set_ebook_progress(0x1000ULL+i, i, 30);
    assert(s_ram.ebook_count==PLAYER_SETTINGS_EBOOK_MAX);
    assert(player_settings_get_ebook_progress(0x1000ULL+19,&page,&pages));
    puts("PASS ebook progress round-trips and uses a bounded 16-entry LRU table");
    len=encode(&s_ram,encoded);
    size_t f10=SETTINGS_HEADER;
    while (f10+3<=len && encoded[f10]!=10) f10+=3U+get16(encoded+f10+1);
    assert(f10+3<len && encoded[f10]==10);
    size_t e10=f10+3;
    put32(encoded+e10+1+8+4,0); /* pages=0 -> invalid */
    put32(encoded+8,crc32(encoded+12,len-12));
    assert(decode(encoded,len,&after)==ESP_ERR_INVALID_ARG);
    puts("PASS invalid/zero-page ebook progress is rejected by the codec");

    /* 闹钟槽位 TLV（id 13）随同一份设置 blob 保存/恢复；越界字段必须拒绝。 */
    memset(alarm_double,0,sizeof(alarm_double));
    alarm_double[0].enabled=true; alarm_double[0].hour=9; alarm_double[0].minute=30;
    alarm_double[0].wday_mask=0x7F;
    alarm_double[4].enabled=true; alarm_double[4].hour=23; alarm_double[4].minute=59;
    alarm_double[4].wday_mask=0x15;
    player_settings_capture(&after);
    assert(after.alarm[0].enabled && after.alarm[0].hour==9 &&
           after.alarm[0].minute==30 && after.alarm[0].wday_mask==0x7F);
    assert(player_settings_save(&after)==ESP_OK);
    reboot_ram(); assert(player_settings_init()==ESP_OK);
    alarm_slot_t restored[ALARM_COUNT];
    player_settings_get_alarms(restored);
    assert(restored[0].enabled && restored[0].hour==9 && restored[0].minute==30 &&
           restored[0].wday_mask==0x7F);
    assert(restored[4].enabled && restored[4].hour==23 && restored[4].minute==59 &&
           restored[4].wday_mask==0x15);
    assert(!restored[1].enabled && restored[1].hour==0 && restored[1].minute==0);
    len=encode(&after,encoded);
    size_t f13=SETTINGS_HEADER;
    while (f13+3<=len && encoded[f13]!=13) f13+=3U+get16(encoded+f13+1);
    assert(f13+3<len && encoded[f13]==13 && get16(encoded+f13+1)==ALARM_COUNT*4);
    encoded[f13+3+1]=24; /* hour=24 invalid */
    put32(encoded+8,crc32(encoded+12,len-12));
    assert(decode(encoded,len,&after)==ESP_ERR_INVALID_ARG);
    puts("PASS alarm slots round-trip through settings TLV and reject invalid fields");
    return 0;
}
