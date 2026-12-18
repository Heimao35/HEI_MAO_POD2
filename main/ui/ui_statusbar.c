/**
 * @file ui_statusbar.c
 * @brief 状态栏实现 —— 透明背景，显示连接状态、时间、电量
 *
 * 布局：高度 UI_STATUSBAR_HEIGHT(38px)，宽度铺满屏幕，背景为低不透明度黑色。
 * 左侧 flex 容器放 WiFi/BT/耳机/SD/闹钟/扬声器模块图标(20px字体)，
 * 中间放时间，右侧放电量百分比 + 电池图标(26px字体) + 充电闪电。
 * 右侧容器使用固定宽度避免百分比文字被裁切。
 * 闹钟图标与通知栏事件图标同为 LV_SYMBOL_BELL，仅当任意一个闹钟槽位
 * 处于启用状态时显示（表示已设闹钟待触发），全部关闭后立即隐藏。
 * 扬声器模块图标追加在左侧图标组末尾，使用 LV_SYMBOL_VOLUME_MAX
 * （喇叭+声波），仅当 module_manager 在开机识别到 MAX98357A 扬声器
 * 扩展模块后显示；它与耳机图标可同时存在（模块固定插入、耳机可另插）。
 */

#include "ui_statusbar.h"
#include <stdio.h>
#include "alarm.h"
#include "ui_fonts.h"

static lv_obj_t *s_bar        = NULL;
static lv_obj_t *s_icon_wifi  = NULL;
static lv_obj_t *s_icon_bt    = NULL;
static lv_obj_t *s_icon_hp    = NULL;
static lv_obj_t *s_icon_sd    = NULL;
static lv_obj_t *s_icon_alarm = NULL;
static lv_obj_t *s_icon_speaker = NULL;
static lv_obj_t *s_time_lbl  = NULL;
static lv_obj_t *s_batt_pct  = NULL;
static lv_obj_t *s_batt_icon = NULL;
static lv_obj_t *s_charge    = NULL;

static const char *battery_symbol(uint8_t pct)
{
    if (pct > 87)  return LV_SYMBOL_BATTERY_FULL;
    if (pct > 62)  return LV_SYMBOL_BATTERY_3;
    if (pct > 37)  return LV_SYMBOL_BATTERY_2;
    if (pct > 12)  return LV_SYMBOL_BATTERY_1;
    return LV_SYMBOL_BATTERY_EMPTY;
}

/** 状态栏图标字体大小，增大使图标更大 */
#define SB_ICON_FONT  (&lv_font_montserrat_20)
/** 电池图标从 22px 调大到 26px，沿用已编译的 LVGL 符号字体。
 * 仍放在原 120px 右侧容器中并垂直居中；不改变状态栏高度、触摸区域
 * 或左右区域的位置。充电闪电独立保留原字号和金色。 */
#define SB_BATT_FONT  (&lv_font_montserrat_26)
/** 状态栏文字字体 */
#define SB_TEXT_FONT  (ui_font_16())

void ui_statusbar_create(lv_obj_t *parent)
{
    s_bar = lv_obj_create(parent);
    lv_obj_set_size(s_bar, UI_HOR_RES, UI_STATUSBAR_HEIGHT);
    lv_obj_align(s_bar, LV_ALIGN_TOP_MID, 0, 0);
    /* 为不同封面/页面上的浅色状态图标增加轻微衬底，只混合背景。
     * 左右子容器继续透明，避免叠加变暗；状态栏尺寸与手势冒泡不变。 */
    lv_obj_set_style_bg_color(s_bar, UI_STATUSBAR_BG_COLOR, 0);
    lv_obj_set_style_bg_opa(s_bar, UI_STATUSBAR_BG_OPA, 0);
    lv_obj_set_style_radius(s_bar, 0, 0);
    lv_obj_set_style_border_width(s_bar, 0, 0);
    lv_obj_set_style_pad_all(s_bar, 0, 0);
    lv_obj_set_style_pad_left(s_bar, 8, 0);
    lv_obj_set_style_pad_right(s_bar, 8, 0);
    lv_obj_remove_flag(s_bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_bar, LV_OBJ_FLAG_EVENT_BUBBLE);

    /* ========== 左侧图标区 ========== */
    lv_obj_t *left = lv_obj_create(s_bar);
    lv_obj_set_size(left, LV_SIZE_CONTENT, UI_STATUSBAR_HEIGHT);
    lv_obj_align(left, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_bg_opa(left, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(left, 0, 0);
    lv_obj_set_style_pad_all(left, 0, 0);
    lv_obj_set_flex_flow(left, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(left, 5, 0);
    lv_obj_set_flex_align(left, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(left, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(left, LV_OBJ_FLAG_EVENT_BUBBLE);

    s_icon_wifi = lv_label_create(left);
    lv_label_set_text(s_icon_wifi, LV_SYMBOL_WIFI);
    lv_obj_set_style_text_color(s_icon_wifi, UI_COLOR_STATUS_TEXT, 0);
    lv_obj_set_style_text_font(s_icon_wifi, SB_ICON_FONT, 0);
    lv_obj_add_flag(s_icon_wifi, LV_OBJ_FLAG_HIDDEN);

    s_icon_bt = lv_label_create(left);
    lv_label_set_text(s_icon_bt, LV_SYMBOL_BLUETOOTH);
    lv_obj_set_style_text_color(s_icon_bt, UI_COLOR_STATUS_TEXT, 0);
    lv_obj_set_style_text_font(s_icon_bt, SB_ICON_FONT, 0);
    lv_obj_add_flag(s_icon_bt, LV_OBJ_FLAG_HIDDEN);

    s_icon_hp = lv_label_create(left);
    lv_label_set_text(s_icon_hp, LV_SYMBOL_AUDIO);
    lv_obj_set_style_text_color(s_icon_hp, UI_COLOR_STATUS_TEXT, 0);
    lv_obj_set_style_text_font(s_icon_hp, SB_ICON_FONT, 0);
    lv_obj_add_flag(s_icon_hp, LV_OBJ_FLAG_HIDDEN);

    s_icon_sd = lv_label_create(left);
    lv_label_set_text(s_icon_sd, LV_SYMBOL_SD_CARD);
    lv_obj_set_style_text_color(s_icon_sd, UI_COLOR_STATUS_TEXT, 0);
    lv_obj_set_style_text_font(s_icon_sd, SB_ICON_FONT, 0);
    lv_obj_add_flag(s_icon_sd, LV_OBJ_FLAG_HIDDEN);

    /* 闹钟图标：与通知栏闹钟事件使用同一个 LV_SYMBOL_BELL 符号，追加在
     * 左侧图标组末尾，不改变原有 WiFi/蓝牙/耳机/SD 的顺序与间距。
     * 只要任意一个闹钟槽位被启用就显示；默认隐藏。 */
    s_icon_alarm = lv_label_create(left);
    lv_label_set_text(s_icon_alarm, LV_SYMBOL_BELL);
    lv_obj_set_style_text_color(s_icon_alarm, UI_COLOR_STATUS_TEXT, 0);
    lv_obj_set_style_text_font(s_icon_alarm, SB_ICON_FONT, 0);
    lv_obj_add_flag(s_icon_alarm, LV_OBJ_FLAG_HIDDEN);

    /* 扬声器扩展模块图标：追加在左侧图标组末尾，保持原有图标的顺序、
     * 间距与字号不变。使用内置 LV_SYMBOL_VOLUME_MAX（喇叭+声波），
     * 默认隐藏；开机识别到 MAX98357A 扬声器模块后由状态刷新显示。 */
    s_icon_speaker = lv_label_create(left);
    lv_label_set_text(s_icon_speaker, LV_SYMBOL_VOLUME_MAX);
    lv_obj_set_style_text_color(s_icon_speaker, UI_COLOR_STATUS_TEXT, 0);
    lv_obj_set_style_text_font(s_icon_speaker, SB_ICON_FONT, 0);
    lv_obj_add_flag(s_icon_speaker, LV_OBJ_FLAG_HIDDEN);

    /* ========== 中间时间 ========== */
    s_time_lbl = lv_label_create(s_bar);
    lv_label_set_text(s_time_lbl, "--:--");
    lv_obj_set_style_text_color(s_time_lbl, UI_COLOR_STATUS_TEXT, 0);
    lv_obj_set_style_text_font(s_time_lbl, SB_TEXT_FONT, 0);
    lv_obj_align(s_time_lbl, LV_ALIGN_CENTER, 0, 0);

    /* ========== 右侧电量区 ========== */
    /* 使用固定宽度 120px 避免 LV_SIZE_CONTENT 导致百分比文字被裁切 */
    lv_obj_t *right = lv_obj_create(s_bar);
    lv_obj_set_size(right, 120, UI_STATUSBAR_HEIGHT);
    lv_obj_align(right, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_bg_opa(right, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(right, 0, 0);
    lv_obj_set_style_pad_all(right, 0, 0);
    lv_obj_set_flex_flow(right, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(right, 4, 0);
    lv_obj_set_flex_align(right, LV_FLEX_ALIGN_END,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(right, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(right, LV_OBJ_FLAG_EVENT_BUBBLE);

    /* 电量百分比文字 —— 使用与图标相同的字体避免裁切 */
    s_batt_pct = lv_label_create(right);
    /* 首次 PMIC 采样前明确表示未知，避免开机展示固定的虚假电量。 */
    lv_label_set_text(s_batt_pct, "--%");
    lv_obj_set_style_text_color(s_batt_pct, UI_COLOR_STATUS_TEXT, 0);
    lv_obj_set_style_text_font(s_batt_pct, SB_TEXT_FONT, 0);

    /* 电池图标 —— 使用更大字体以清晰显示 */
    s_batt_icon = lv_label_create(right);
    lv_label_set_text(s_batt_icon, LV_SYMBOL_BATTERY_EMPTY);
    lv_obj_set_style_text_color(s_batt_icon, UI_COLOR_STATUS_TEXT, 0);
    lv_obj_set_style_text_font(s_batt_icon, SB_BATT_FONT, 0);

    /* 充电闪电符号，默认隐藏 */
    s_charge = lv_label_create(right);
    lv_label_set_text(s_charge, LV_SYMBOL_CHARGE);
    lv_obj_set_style_text_color(s_charge, UI_COLOR_CHARGE, 0);
    lv_obj_set_style_text_font(s_charge, ui_font_14(), 0);
    lv_obj_add_flag(s_charge, LV_OBJ_FLAG_HIDDEN);
}

void ui_statusbar_update(void)
{
    if (!s_bar) return;
    ui_device_state_t *st = ui_get_device_state();
    char buf[16];

    if (st->wifi_connected)     lv_obj_remove_flag(s_icon_wifi, LV_OBJ_FLAG_HIDDEN);
    else                        lv_obj_add_flag(s_icon_wifi, LV_OBJ_FLAG_HIDDEN);
    if (st->bt_connected)       lv_obj_remove_flag(s_icon_bt, LV_OBJ_FLAG_HIDDEN);
    else                        lv_obj_add_flag(s_icon_bt, LV_OBJ_FLAG_HIDDEN);
    if (st->headphone_inserted) lv_obj_remove_flag(s_icon_hp, LV_OBJ_FLAG_HIDDEN);
    else                        lv_obj_add_flag(s_icon_hp, LV_OBJ_FLAG_HIDDEN);
    if (st->sd_card_inserted)   lv_obj_remove_flag(s_icon_sd, LV_OBJ_FLAG_HIDDEN);
    else                        lv_obj_add_flag(s_icon_sd, LV_OBJ_FLAG_HIDDEN);
    /* 任意闹钟槽位启用即显示状态栏闹钟图标；只读 alarm RAM（临界区短），
     * 不访问 Flash/I2C。 */
    if (alarm_any_enabled())    lv_obj_remove_flag(s_icon_alarm, LV_OBJ_FLAG_HIDDEN);
    else                        lv_obj_add_flag(s_icon_alarm, LV_OBJ_FLAG_HIDDEN);
    /* 扬声器模块是否插入只在开机识别一次；这里仅读 RAM 状态。 */
    if (st->speaker_module_present)
                                lv_obj_remove_flag(s_icon_speaker, LV_OBJ_FLAG_HIDDEN);
    else                        lv_obj_add_flag(s_icon_speaker, LV_OBJ_FLAG_HIDDEN);

    /* 未校准/失联时不用旧演示时间冒充 RTC，保持原时间位置与字号。 */
    if(st->time_valid) snprintf(buf, sizeof(buf), "%02d:%02d", st->hour, st->minute);
    else snprintf(buf,sizeof(buf),"--:--");
    lv_label_set_text(s_time_lbl, buf);

    /* 没有电池、读数越界或 I2C 暂时失败时显示 --% 和空电池。
     * 不把无效读数夹成 0/100%，也不沿用之前的充电图标误导用户。
     * VBUS 状态另存于 st->vbus_present；闪电只代表电池实际充电。 */
    bool battery_known = st->power_valid && st->battery_present && st->battery_pct_valid;
    if (battery_known) snprintf(buf, sizeof(buf), "%u%%", (unsigned)st->battery_pct);
    else snprintf(buf, sizeof(buf), "--%%");
    lv_label_set_text(s_batt_pct, buf);
    lv_label_set_text(s_batt_icon, battery_known ? battery_symbol(st->battery_pct) : LV_SYMBOL_BATTERY_EMPTY);

    if (st->power_valid && st->charging) lv_obj_remove_flag(s_charge, LV_OBJ_FLAG_HIDDEN);
    else              lv_obj_add_flag(s_charge, LV_OBJ_FLAG_HIDDEN);
}

void ui_statusbar_set_visible(bool visible)
{
    if (!s_bar) return;
    if (visible) lv_obj_remove_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
    else         lv_obj_add_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
}

void ui_statusbar_show_time(bool show)
{
    if (!s_time_lbl) return;
    if (show) lv_obj_remove_flag(s_time_lbl, LV_OBJ_FLAG_HIDDEN);
    else      lv_obj_add_flag(s_time_lbl, LV_OBJ_FLAG_HIDDEN);
}

lv_obj_t *ui_statusbar_get_obj(void) { return s_bar; }
