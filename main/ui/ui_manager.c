/**
 * @file ui_manager.c
 * @brief UI 管理器实现 —— 页面切换、边缘手势检测、定时刷新
 *
 * 层级关系（从底到顶）：
 *   1. 模式页面（音乐/视频/图片/电子书/USB 声卡/拍照/时钟/DSH 监控）——
 *      同级互斥，同一时间只显示一个；拍照入口仅在 OV5647 模块检测成功时出现
 *   2. 锁屏页面 —— 覆盖模式页面
 *   3. 模式切换栏（左侧面板）/ 声光调节栏（右侧面板）
 *   4. 设置页面 —— 全屏覆盖
 *   5. 状态栏 —— 始终最顶层（设置页面展开时隐藏）
 *   6. 通知栏 —— 位于 lv_layer_top()，覆盖状态栏并可在所有页面置顶显示
 *
 * 手势检测通过在主屏幕上注册 LVGL 输入事件回调实现。
 */

#include "ui_manager.h"
#include "ui_power_dialog.h"
#include "ui_statusbar.h"
#include "ui_lockscreen.h"
#include "ui_music_player.h"
#include "ui_video_player.h"
#include "ui_image_viewer.h"
#include "ui_ebook.h"
#include "ui_usb_audio.h"
#include "ui_camera.h"
#include "ui_clock_mode.h"
#include "ui_dsh_monitor.h"
#include "ui_notify_bar.h"
#include "ui_mode_panel.h"
#include "ui_adj_panel.h"
#include "ui_settings.h"
#include "ui_clock_settings.h"
#include "ui_motion_settings.h"
#include "ui_bluetooth_settings.h"
#include "ui_wifi_settings.h"
#include "ui_lock_wallpaper_settings.h"
#include "wifi_audio.h"
#include "ui_wallpaper_picker.h"
#include "wallpaper.h"
#include "bt_audio.h"
#include "esp_log.h"

static const char *TAG = "ui_manager";

/* ---- 当前模式 ---- */
static ui_mode_t s_current_mode = UI_MODE_MUSIC;
/* 拍照入口是否可用：只有 camera_module 识别到 OV5647 后为 true。 */
static bool s_camera_available;

/* ---- 各模式页面指针数组，按 ui_mode_t 索引 ---- */
static lv_obj_t *s_mode_pages[UI_MODE_MAX] = {NULL};

/* ---- 固定壁纸层 ----
 * 位置在所有模式页面之下，模式切换只滑动页面对象，壁纸层不参与动画。
 * 图片/视频/电子书首页、USB 声卡与时钟模式主页（番茄钟/闹钟，带半透明
 * 深色遮罩）透出该层；音乐页、锁屏页和闹钟编辑子页保持不透明。没有
 * 设置壁纸时这一层就是原来的 UI_COLOR_PAGE_BG 纯色背景。 */
static lv_obj_t *s_wallpaper_layer;

/* ---- 锁屏遮挡时临时隐藏当前模式页 ----
 * 锁屏页是不透明的全屏对象，但 LVGL 不会因为上层完全遮挡而跳过下层
 * 绘制：锁屏 MJPEG 每帧 invalidate 全屏时，下面的音乐页（全屏模糊背景、
 * 封面、歌词/播放列表）仍会被重新绘制。这里只在锁屏页完全覆盖屏幕后
 * 隐藏当前模式页，滑入/滑出动画期间仍显示，保持原有过渡画面。
 * 仅隐藏 ui_manager 自己显示的模式页；若页面本来就被其他流程隐藏，
 * 不设置标志，解锁时也不会错误地把它显示出来。 */
static bool s_mode_page_hidden_for_lock;

static void lock_page_visibility_cb(bool covered)
{
    lv_obj_t *page = s_mode_pages[s_current_mode];
    if (!page) return;
    if (covered) {
        if (!lv_obj_has_flag(page, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_add_flag(page, LV_OBJ_FLAG_HIDDEN);
            s_mode_page_hidden_for_lock = true;
        }
    } else if (s_mode_page_hidden_for_lock) {
        lv_obj_remove_flag(page, LV_OBJ_FLAG_HIDDEN);
        s_mode_page_hidden_for_lock = false;
    }
}

/* ---- 手势检测状态 ---- */
static lv_point_t s_press_point;   /**< 按下时的坐标 */
static bool s_gesture_detected;    /**< 本次触摸是否已识别手势 */

/** 手势滑动最小距离 (像素)，低于此值不触发手势 */
#define GESTURE_MIN_DIST  40

/* ---- 页面切换动画辅助 ---- */

/** @brief 页面滑出动画完成后隐藏页面 */
static void page_hide_ready(lv_anim_t *a)
{
    lv_obj_t *obj = (lv_obj_t *)a->var;
    lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
}

/** @brief 页面 Y 坐标动画执行回调（模式切换用上下滑动） */
static void page_anim_y_cb(void *obj, int32_t v)
{
    lv_obj_set_y((lv_obj_t *)obj, v);
}

/**
 * @brief 模式切换回调 —— 由模式切换栏按钮触发
 * @param mode 目标模式
 */
static void on_mode_switch(ui_mode_t mode)
{
    ui_manager_switch_mode(mode);
}

/**
 * @brief 手势处理：按下事件 —— 记录起始坐标
 */
static void gesture_pressed_cb(lv_event_t *e)
{
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_indev_get_point(indev, &s_press_point);
    s_gesture_detected = false;
}

/**
 * @brief 手势处理：释放事件 —— 判断手势方向并触发动作
 *
 * 手势规则：
 *   - 起点在状态栏区域且向下滑 → 展开设置页面
 *   - 起点在左边缘且向右滑 → 展开模式切换栏
 *   - 起点在右边缘且向左滑 → 展开声光调节栏
 *   - 锁屏页面下向上滑 → 解锁
 *   - 音乐页面下向上滑 → 展开歌曲列表
 *   - 设置页面下从底部上滑 → 收起设置页面
 */
static void gesture_released_cb(lv_event_t *e)
{
    (void)e;
    /* 关机弹窗是唯一新增模态层；取消后恢复原手势判定和页面动画。 */
    if (ui_power_dialog_is_visible()) return;
    /* DSH 权限审批/配对确认弹窗为顶层模态层，打开期间同样拦截全局手势，
     * 避免边缘模式栏/声光栏或下拉设置意外穿透到遮罩后面。 */
    if (ui_dsh_monitor_is_approval_visible() ||
        ui_dsh_monitor_is_pair_request_visible() ||
        ui_dsh_monitor_is_question_visible()) return;
    /* 子页滚轮/开关独占触摸，不让边缘/底部滑动穿透到原设置页或播放器。
     * 姿态感应子页没有滚轮，但同样必须独占，否则在返回动画途中从底部
     * 上滑会把下层的设置主页收起，留下一个悬空的子页。蓝牙子页含可
     * 滚动设备列表，也必须独占，否则列表拖到端部会把设置主页收起。
     * “锁屏和壁纸”子页与壁纸选择页同理：壁纸页自己处理右滑返回和
     * 缩略图滚动，外层管理器不再响应任何手势。 */
    if (ui_clock_settings_is_visible() || ui_motion_settings_is_visible() ||
        ui_bluetooth_settings_is_visible() ||
        ui_wifi_settings_is_visible() ||
        ui_lock_wallpaper_settings_is_visible() ||
        ui_wallpaper_picker_is_visible() ||
        ui_clock_mode_alarm_edit_visible()) return;
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;

    lv_point_t rel_point;
    lv_indev_get_point(indev, &rel_point);

    int32_t dx = rel_point.x - s_press_point.x;
    int32_t dy = rel_point.y - s_press_point.y;
    int32_t abs_dx = dx > 0 ? dx : -dx;
    int32_t abs_dy = dy > 0 ? dy : -dy;

    /* 滑动距离不够则忽略 */
    if (abs_dx < GESTURE_MIN_DIST && abs_dy < GESTURE_MIN_DIST) return;

    bool is_horizontal = abs_dx > abs_dy;

    /* ---- 设置页面展开时：从底部边缘上滑收起（不能用任意位置上滑，否则无法滚动页面） ---- */
    if (ui_settings_is_visible()) {
        if (!is_horizontal && dy < -GESTURE_MIN_DIST &&
            s_press_point.y > (int32_t)(UI_VER_RES - UI_EDGE_THRESHOLD)) {
            ui_settings_hide();
        }
        return;
    }

    /* ---- 锁屏页面下：上滑解锁，右边缘左滑开声光调节栏 ---- */
    if (ui_lockscreen_is_visible()) {
        if (ui_adj_panel_is_modal()) {
            if (is_horizontal && dx > GESTURE_MIN_DIST) {
                ui_adj_panel_hide();
            }
            return;
        }
        if (!is_horizontal && dy < -GESTURE_MIN_DIST) {
            ui_lockscreen_hide();
            return;
        }
        if (is_horizontal && dx < -GESTURE_MIN_DIST &&
            s_press_point.x > (int32_t)(UI_HOR_RES - UI_EDGE_THRESHOLD)) {
            ui_adj_panel_show();
            return;
        }
        return;
    }

    /* ---- 歌曲列表展开时：上边缘下滑收起，边缘手势仍可展开面板 ---- */
    if (s_current_mode == UI_MODE_MUSIC && ui_music_player_is_playlist_visible()) {
        /* 从上边缘下滑 → 收起歌曲列表 */
        if (!is_horizontal && dy > GESTURE_MIN_DIST &&
            s_press_point.y < (int32_t)UI_EDGE_THRESHOLD) {
            ui_music_player_toggle_playlist(false);
            return;
        }
        /* 左边缘右滑 → 展开模式切换栏 */
        if (is_horizontal && dx > GESTURE_MIN_DIST &&
            s_press_point.x < (int32_t)UI_EDGE_THRESHOLD) {
            ui_mode_panel_show();
            return;
        }
        /* 右边缘左滑 → 展开声光调节栏 */
        if (is_horizontal && dx < -GESTURE_MIN_DIST &&
            s_press_point.x > (int32_t)(UI_HOR_RES - UI_EDGE_THRESHOLD)) {
            ui_adj_panel_show();
            return;
        }
        return; /* 歌曲列表展开时不处理其他手势 */
    }

    /* 完整声光栏保持原手势互斥；按键音量栏不拦截锁屏解锁、模式切换、
     * 设置下拉或播放器手势。实际滑条触摸由控件接收，不冒泡到这里。 */
    if (ui_mode_panel_is_visible() || ui_adj_panel_is_modal()) return;

    /* ---- 从状态栏区域下滑 → 展开设置页面 ----
     * 全屏视频/图片查看时状态栏已隐藏，不允许再用同一手势把设置页盖到
     * 内容上；左右边缘的模式栏/声光栏不受影响，仍是全屏时可用的浮层。 */
    if (!(s_current_mode == UI_MODE_VIDEO && ui_video_player_is_player_active()) &&
        !(s_current_mode == UI_MODE_IMAGE && ui_image_viewer_is_fullscreen_active()) &&
        !(s_current_mode == UI_MODE_EBOOK && ui_ebook_is_reader_active()) &&
        !is_horizontal && dy > GESTURE_MIN_DIST &&
        s_press_point.y < (int32_t)UI_STATUSBAR_HEIGHT) {
        ui_settings_show();
        return;
    }

    /* ---- 左边缘右滑 → 展开模式切换栏 ---- */
    if (is_horizontal && dx > GESTURE_MIN_DIST &&
        s_press_point.x < (int32_t)UI_EDGE_THRESHOLD) {
        ui_mode_panel_show();
        return;
    }

    /* ---- 右边缘左滑 → 展开声光调节栏 ---- */
    if (is_horizontal && dx < -GESTURE_MIN_DIST &&
        s_press_point.x > (int32_t)(UI_HOR_RES - UI_EDGE_THRESHOLD)) {
        ui_adj_panel_show();
        return;
    }

    /* ---- 时钟模式：非边缘左右滑动切换番茄钟（默认）/闹钟子页 ----
     * 位于边缘面板手势之后，因此左右边缘滑动仍优先打开模式栏/声光栏；
     * 圆环拖动对象已关闭 EVENT_BUBBLE，不会把拖动圆盘误判成切页。
     * 竖向滑动在此页不触发任何操作，直接返回避免落入音乐页手势。 */
    if (s_current_mode == UI_MODE_CLOCK) {
        if (is_horizontal && dx < -GESTURE_MIN_DIST) {
            ui_clock_mode_show_page(UI_CLOCK_PAGE_ALARM);
        } else if (is_horizontal && dx > GESTURE_MIN_DIST) {
            ui_clock_mode_show_page(UI_CLOCK_PAGE_POMODORO);
        }
        return;
    }

    /* ---- 音乐播放器下的手势 ---- */
    /*
     * 歌词区域内的竖向拖动由 LVGL 原生滚动接管，不展开歌曲列表。
     * 按手势起点判断，避免手指滑出视口后突然展开列表；横向手势
     * 仍保留原有的上一首/下一首操作，其他区域展开/收起规则不变。
     */
    if (s_current_mode == UI_MODE_MUSIC &&
        ui_music_player_is_lyric_point(s_press_point.x, s_press_point.y) && !is_horizontal) {
        return;
    }

    if (s_current_mode == UI_MODE_MUSIC) {
        /* 非边缘上滑 → 展开歌曲列表 */
        if (!is_horizontal && dy < -GESTURE_MIN_DIST &&
            s_press_point.x > (int32_t)UI_EDGE_THRESHOLD &&
            s_press_point.x < (int32_t)(UI_HOR_RES - UI_EDGE_THRESHOLD)) {
            ui_music_player_toggle_playlist(true);
            return;
        }
        /* 非边缘左滑 → 下一首（封面向左滑出） */
        if (is_horizontal && dx < -GESTURE_MIN_DIST &&
            s_press_point.x > (int32_t)UI_EDGE_THRESHOLD &&
            s_press_point.x < (int32_t)(UI_HOR_RES - UI_EDGE_THRESHOLD)) {
            ui_music_player_next_animated();
            return;
        }
        /* 非边缘右滑 → 上一首（封面向右滑出） */
        if (is_horizontal && dx > GESTURE_MIN_DIST &&
            s_press_point.x > (int32_t)UI_EDGE_THRESHOLD &&
            s_press_point.x < (int32_t)(UI_HOR_RES - UI_EDGE_THRESHOLD)) {
            ui_music_player_prev_animated();
            return;
        }
    }
}

/** @brief LVGL 定时器回调 —— 每秒刷新状态栏和锁屏时间。 */
static void periodic_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    ui_clock_settings_update(); /* RAM 快照，无 I2C；先发布再绘制真实时间。 */
    /* 状态栏蓝牙图标只表示“A2DP 链路已连接”，不表示“蓝牙开关已打开”
     * 或“正在扫描”。这里在后端先确认连接后写共享状态，随后
     * ui_statusbar_update() 才会显示图标；断开或关闭时同样在本周期内
     * 隐藏。读取是原子快照，不访问 SDIO/协议栈。 */
    ui_get_device_state()->bt_connected = bt_audio_is_connected();
    /* Wi-Fi 状态栏图标只表示已连接并获得 IP；原子快照，不访问 SDIO。 */
    ui_get_device_state()->wifi_connected = wifi_audio_is_connected();
    ui_statusbar_update();
    /* 蓝牙/Wi-Fi 开关可能由另一入口互斥改变，设置页可见时同步两个
     * 入口配色；函数内部在状态未变化时不触碰标签/样式。 */
    if (ui_settings_is_visible()) {
        ui_settings_refresh_bluetooth();
        ui_settings_refresh_wifi();
    }
    /* U4 的 FW_INFO 可能在本页打开期间到达；只在设置页可见时刷新
     * Vx.x.x(x.x.x)，文本未变化时函数内部不触碰标签。 */
    if (ui_settings_is_visible()) ui_settings_refresh_version();
    ui_lockscreen_update();
}

/**
 * @brief 初始化整个 UI 系统
 *
 * 创建顺序决定了 z-order（后创建的在上层）：
 *   1. 各模式页面（只显示当前模式，其余隐藏）
 *   2. 锁屏页面（默认可见，覆盖模式页面）
 *   3. 模式切换栏、声光调节栏（默认隐藏）
 *   4. 设置页面（默认隐藏）
 *   5. 状态栏（始终最顶层）
 *   6. 注册手势检测和定时刷新
 */
void ui_manager_init(void)
{
    lv_obj_t *scr = lv_screen_active();

#if LV_USE_THEME_DEFAULT
    /* 沿用当前显示器、字体及原主题明暗配置，仅替换主/辅颜色。
     * 默认主题也必须同步，否则未显式设色的旋钮/焦点框仍会继承蓝绿色。
     * 不替换成另一套主题，避免引入新的尺寸、间距或状态动画。 */
    lv_display_t *display = lv_obj_get_display(scr);
    lv_theme_t *theme = lv_theme_default_init(display, UI_COLOR_ACCENT,
                                              UI_COLOR_TEXT_SECONDARY,
                                              LV_THEME_DEFAULT_DARK,
                                              lv_theme_get_font_normal(scr));
    lv_display_set_theme(display, theme);
#endif

    /* 主屏幕样式：黑色背景，无滚动 */
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    /* ---- 0. 固定壁纸层 ----
     * 必须是屏幕的第一个子对象：位于音乐/视频/图片/电子书页面和锁屏
     * 之下。使用与模式页相同的底色，没有壁纸时视觉完全不变。
     * 该层不接触摸、不滚动，作为背景不参与任何手势或模式切换动画。 */
    s_wallpaper_layer = lv_obj_create(scr);
    lv_obj_set_size(s_wallpaper_layer, UI_HOR_RES, UI_VER_RES);
    lv_obj_set_pos(s_wallpaper_layer, 0, 0);
    lv_obj_set_style_bg_color(s_wallpaper_layer, UI_COLOR_PAGE_BG, 0);
    lv_obj_set_style_bg_opa(s_wallpaper_layer, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_wallpaper_layer, 0, 0);
    lv_obj_set_style_radius(s_wallpaper_layer, 0, 0);
    lv_obj_set_style_pad_all(s_wallpaper_layer, 0, 0);
    lv_obj_remove_flag(s_wallpaper_layer,
                       LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    wallpaper_create_canvas(s_wallpaper_layer);

    /* ---- 1. 创建各模式页面 ---- */
    ui_music_player_create(scr);
    s_mode_pages[UI_MODE_MUSIC] = ui_music_player_get_page();

    ui_video_player_create(scr);
    s_mode_pages[UI_MODE_VIDEO] = ui_video_player_get_page();

    ui_image_viewer_create(scr);
    s_mode_pages[UI_MODE_IMAGE] = ui_image_viewer_get_page();

    ui_ebook_create(scr);
    s_mode_pages[UI_MODE_EBOOK] = ui_ebook_get_page();

    /* USB 声卡：真实页面（壁纸背景 + 全宽控制台），进入/离开模式时由
     * ui_usb_audio 转交给 usb_audio worker 管理 USB 枚举与音频会话。
     * 拍照页只维护 canvas/提示，CSI/ISP/PPA 由 camera_preview worker
     * 在进入模式后异步启动；相机入口默认隐藏，等模块检测成功再显示。 */
    ui_usb_audio_create(scr);
    s_mode_pages[UI_MODE_USB_AUDIO] = ui_usb_audio_get_page();
    ui_camera_create(scr);
    s_mode_pages[UI_MODE_CAMERA] = ui_camera_get_page();

    /* 时钟模式：默认番茄钟 + 右侧闹钟占位，页面本身不透明、默认隐藏；
     * 子页切换与倒计时/通知栏同步由 ui_clock_mode 内部负责，进入该模式
     * 时由 ui_manager_switch_mode 调用 on_mode_enter 强制回到番茄钟。 */
    ui_clock_mode_create(scr);
    s_mode_pages[UI_MODE_CLOCK] = ui_clock_mode_get_page();

    /* DSH 监控模式：深色不透明页面（会话标题/任务状态/底部停止键），
     * 审批弹窗在首次显示时惰性创建于 lv_layer_top。本轮只创建 UI 骨架，
     * 不启动网络、TLS 或配对流程；后续由 DSH 后端通过页面接口更新。 */
    ui_dsh_monitor_create(scr);
    s_mode_pages[UI_MODE_DSH] = ui_dsh_monitor_get_page();

    /* 默认只显示音乐页面，其余隐藏 */
    for (int i = 0; i < UI_MODE_MAX; i++) {
        if (i != (int)s_current_mode && s_mode_pages[i]) {
            lv_obj_add_flag(s_mode_pages[i], LV_OBJ_FLAG_HIDDEN);
        }
    }

    /* ---- 2. 锁屏页面（默认可见） ---- */
    ui_lockscreen_create(scr);
    /* 锁屏默认可见：注册遮挡回调并同步当前状态。锁屏 MJPEG 运行时
     * 不再重绘被不透明锁屏页遮住的模式页；滑入/滑出期间仍显示。 */
    ui_lockscreen_set_visibility_cb(lock_page_visibility_cb);
    lock_page_visibility_cb(ui_lockscreen_is_visible());

    /* ---- 3. 面板 ---- */
    ui_mode_panel_create(scr);
    ui_mode_panel_set_callback(on_mode_switch);

    ui_adj_panel_create(scr);

    /* ---- 4. 设置页面 ---- */
    ui_settings_create(scr);
    ui_clock_settings_create(scr);
    /* 姿态感应设置页与时钟设置页同级，均为覆盖在设置主页上的全屏子页。
     * 创建顺序在状态栏之前，保持原有 z-order；显示时再 move_foreground，
     * 不改变各模式页面、锁屏、面板和状态栏的既有顺序。 */
    ui_motion_settings_create(scr);
    /* 蓝牙设置子页与时钟/姿态子页同级，创建在状态栏之前以保持原有
     * z-order；显示时再 move_foreground。它上电默认关闭，不读 NVS、
     * 不启动扫描，因此这里只建对象，不影响开机时间。 */
    ui_bluetooth_settings_create(scr);
    /* Wi-Fi 设置/配网子页与蓝牙子页同级；上电默认关闭，不读 NVS、
     * 不启动扫描，弹窗/键盘只在首次点击网络时惰性创建。 */
    ui_wifi_settings_create(scr);
    /* “锁屏和壁纸”子页（防误触/锁屏设置占位/壁纸入口）与上述子页同级，
     * 创建在状态栏之前以保持原有 z-order；壁纸选择页也在此创建，
     * 它只在被打开时 move_foreground，并把状态栏重新置顶。 */
    ui_lock_wallpaper_settings_create(scr);
    ui_wallpaper_picker_create(scr);

    /* ---- 5. 状态栏（主屏幕最顶层） ---- */
    ui_statusbar_create(scr);
    /* 锁屏默认不显示时间 */
    ui_statusbar_show_time(false);
    /* 立即按已恢复的闹钟等 RAM 状态刷新一次图标，避免解锁后等待 1 秒
     * 周期才看到状态栏闹钟图标。 */
    ui_statusbar_update();

    /* ---- 5.1 通知栏（lv_layer_top 最顶层浮层） ----
     * 独立于主屏幕创建，始终高于状态栏/模式页/锁屏/设置页；展开时覆盖
     * 状态栏区域，收起时只有条自身区域参与命中，不影响页面手势。后续
     * 弹出的电源/OTA 模态弹窗创建在同层更上方，仍可覆盖通知栏。 */
    ui_notify_bar_create();

    /* ---- 6. 手势检测 —— 在主屏幕上捕获按下和释放事件 ---- */
    lv_obj_add_event_cb(scr, gesture_pressed_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(scr, gesture_released_cb, LV_EVENT_RELEASED, NULL);

    /* ---- 7. 定时刷新（每 1000ms 刷新状态栏和锁屏时间） ---- */
    lv_timer_create(periodic_timer_cb, 1000, NULL);

    ESP_LOGI(TAG, "UI manager initialized");
}

/**
 * @brief 切换到指定模式页面
 *
 * 当前页面向左滑出 + 目标页面从右滑入（如果目标在当前右边）
 * 或当前页面向右滑出 + 目标页面从左滑入（如果目标在当前左边）。
 * 动画只播放一次，不经过中间页面。
 *
 * @param mode 目标模式
 */
void ui_manager_switch_mode(ui_mode_t mode)
{
    if (mode == s_current_mode || mode >= UI_MODE_MAX) return;
    if (mode == UI_MODE_CAMERA && !s_camera_available) return;
    /* 锁屏遮挡期间当前模式页被临时隐藏。锁屏手势已经禁止打开模式栏，
     * 这里兜底阻止其他调用路径在隐藏状态下切换页面，避免解锁后残留
     * 一个被错误隐藏的旧页面。 */
    if (ui_lockscreen_is_visible()) return;

    /* 离开视频模式前先停播放并释放视频 JPEG/缩略图资源；该调用只投递
     * 请求，不等待 SD/解码，因此可以在 LVGL 回调中安全执行。图片查看器
     * 同样先收起全屏/总览，避免它的 JPEG worker 与新页面同时解码。 */
    if (s_current_mode == UI_MODE_VIDEO) ui_video_player_on_mode_leave();
    if (s_current_mode == UI_MODE_IMAGE) ui_image_viewer_on_mode_leave();
    if (s_current_mode == UI_MODE_EBOOK) ui_ebook_on_mode_leave();
    /* 离开 USB 声卡：只投递通知，worker 在锁外恢复充电电流并软断开USB。 */
    if (s_current_mode == UI_MODE_USB_AUDIO) ui_usb_audio_on_mode_leave();
    /* 离开拍照：恢复音量键语义、投递停止预览并隐藏 canvas。 */
    if (s_current_mode == UI_MODE_CAMERA) ui_camera_on_mode_leave();
    /* 离开时钟：停止子页切换动画并复位拖动状态；后台番茄钟/提醒继续运行。 */
    if (s_current_mode == UI_MODE_CLOCK) ui_clock_mode_on_mode_leave();
    /* 离开 DSH 监控：关闭顶层审批弹窗，避免模态残留在其他模式/锁屏上。 */
    if (s_current_mode == UI_MODE_DSH) ui_dsh_monitor_on_mode_leave();

    lv_obj_t *old_page = s_mode_pages[s_current_mode];
    lv_obj_t *new_page = s_mode_pages[mode];
    if (!old_page || !new_page) return;

    /* 判断滑动方向：目标模式序号大于当前 → 向上滑出（新页面从下方滑入） */
    bool slide_up = (mode > s_current_mode);
    int32_t out_target = slide_up ? -(int32_t)UI_VER_RES : (int32_t)UI_VER_RES;
    int32_t in_start   = slide_up ? (int32_t)UI_VER_RES : -(int32_t)UI_VER_RES;

    /* 旧页面滑出动画 */
    lv_anim_t a_out;
    lv_anim_init(&a_out);
    lv_anim_set_var(&a_out, old_page);
    lv_anim_set_values(&a_out, 0, out_target);
    lv_anim_set_duration(&a_out, UI_ANIM_DURATION_MS);
    lv_anim_set_path_cb(&a_out, UI_ANIM_PATH);
    lv_anim_set_exec_cb(&a_out, page_anim_y_cb);
    lv_anim_set_completed_cb(&a_out, page_hide_ready);
    lv_anim_start(&a_out);

    /* 新页面滑入动画 */
    lv_obj_remove_flag(new_page, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_y(new_page, in_start);

    lv_anim_t a_in;
    lv_anim_init(&a_in);
    lv_anim_set_var(&a_in, new_page);
    lv_anim_set_values(&a_in, in_start, 0);
    lv_anim_set_duration(&a_in, UI_ANIM_DURATION_MS);
    lv_anim_set_path_cb(&a_in, UI_ANIM_PATH);
    lv_anim_set_exec_cb(&a_in, page_anim_y_cb);
    lv_anim_start(&a_in);

    s_current_mode = mode;
    /* 进入视频模式只准备列表/索引，不自动播放；播放由用户点预览图触发。 */
    if (mode == UI_MODE_VIDEO) ui_video_player_on_mode_enter();
    /* 图片模式回到两个文件夹入口；未扫描或卡代次变化时投递一次后台扫描。 */
    if (mode == UI_MODE_IMAGE) ui_image_viewer_on_mode_enter();
    /* 电子书模式回到书库入口；阅读页在离开时已关闭并释放正文。 */
    if (mode == UI_MODE_EBOOK) ui_ebook_on_mode_enter();
    /* USB 声卡：开始等待 VBUS/主机握手；真正初始化在锁外。 */
    if (mode == UI_MODE_USB_AUDIO) ui_usb_audio_on_mode_enter();
    /* 拍照：开始异步暂停音乐/初始化摄像头；页面先显示准备提示。 */
    if (mode == UI_MODE_CAMERA) ui_camera_on_mode_enter();
    /* 时钟：每次进入都无动画复位到番茄钟页并刷新当前计时/通知状态。 */
    if (mode == UI_MODE_CLOCK) ui_clock_mode_on_mode_enter();
    /* DSH 监控：保留上次发布的状态；后续后端在此发起连接/刷新。 */
    if (mode == UI_MODE_DSH) ui_dsh_monitor_on_mode_enter();
    ESP_LOGI(TAG, "Switched to mode %d", (int)mode);
}

/**
 * @brief 获取当前活跃模式
 * @return 当前 ui_mode_t
 */
ui_mode_t ui_manager_get_current_mode(void)
{
    return s_current_mode;
}

void ui_manager_set_camera_available(bool available)
{
    if (!lvgl_port_lock(50)) {
        ESP_LOGW(TAG, "Camera availability not published: LVGL busy");
        return;
    }
    s_camera_available = available;
    ui_mode_panel_set_available(UI_MODE_CAMERA, available);
    if (!available && s_current_mode == UI_MODE_CAMERA &&
        !ui_lockscreen_is_visible()) {
        ui_mode_panel_hide();
        ui_manager_switch_mode(UI_MODE_MUSIC);
    }
    lvgl_port_unlock();
    ESP_LOGI(TAG, "Camera entry %s", available ? "available" : "hidden");
}

void ui_manager_set_speaker_available(bool available)
{
    if (!lvgl_port_lock(50)) {
        ESP_LOGW(TAG, "Speaker module state not published: LVGL busy");
        return;
    }
    /* 仅更新状态栏图标的数据源；扬声器是否实际参与播放由 audio_output
     * 根据模块类型、耳机和蓝牙状态在音频任务内决定。 */
    ui_get_device_state()->speaker_module_present = available;
    ui_statusbar_update();
    lvgl_port_unlock();
    ESP_LOGI(TAG, "Speaker module icon %s", available ? "shown" : "hidden");
}

/**
 * @brief 进入锁屏
 */
void ui_manager_lock(void)
{
    /* 电源键锁屏时收起原有浮层，防止设置页/面板继续盖住锁屏。
     * 仅复用原收起动画，不改变这些页面自身的手势、布局及动画曲线。 */
    ui_clock_settings_close_for_lock();
    ui_clock_mode_close_for_lock();
    ui_motion_settings_close_for_lock();
    /* 蓝牙子页同样收起并停止扫描；蓝牙连接和音频输出不在锁屏时断开。 */
    ui_bluetooth_settings_close_for_lock();
    /* Wi-Fi 配网页收起弹窗/键盘并停止扫描；已建立的 Wi-Fi 连接保持。 */
    ui_wifi_settings_close_for_lock();
    /* DSH 监控的审批弹窗位于顶层，锁屏前必须隐藏，避免覆盖锁屏页。 */
    ui_dsh_monitor_close_for_lock();
    /* 壁纸选择页先于它所属的“锁屏和壁纸”子页收起：取消缩略图/全屏
     * 解码并恢复图片查看器回调，避免锁屏 MJPEG 与图片 JPEG 同时解码。 */
    ui_wallpaper_picker_close_for_lock();
    ui_lock_wallpaper_settings_close_for_lock();
    /* 锁屏 MJPEG 和视频播放器不能同时占用硬件 JPEG。这里先隐藏播放器并
     * 投递停止请求（保留已加载的列表页/缩略图），锁屏动画会等待视频
     * worker 空闲后再解码。图片查看器同样收起全屏并取消在途请求。 */
    ui_video_player_close_for_lock();
    ui_image_viewer_close_for_lock();
    /* 先停止 CSI/ISP/PPA 并恢复音量键，再让锁屏 MJPEG 独占显示资源。 */
    ui_camera_close_for_lock();
    /* 阅读页会占用较大正文缓冲，锁屏时关闭并释放；书库/首页状态保留。 */
    ui_ebook_close_for_lock();
    ui_settings_hide();
    ui_mode_panel_hide();
    ui_adj_panel_hide();
    ui_lockscreen_show();
    ui_statusbar_set_visible(true);
    lv_display_trigger_activity(lv_display_get_default());
}
