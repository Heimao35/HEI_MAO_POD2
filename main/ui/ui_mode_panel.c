/**
 * @file ui_mode_panel.c
 * @brief 模式切换栏实现
 *
 * 结构：
 *   s_overlay  全屏透明命中层（不绘制任何颜色，只负责点击空白收起面板）
 *   s_panel    左侧面板容器，宽 UI_MODE_PANEL_WIDTH
 *     └─ 纵向排列的圆角矩形按钮，每个代表一个模式
 *
 * 模式顺序：音乐、视频、图片、电子书、USB 声卡、时钟、DSH 监控、拍照。
 * 按钮仍是 80x80、间距 12px；八个按钮的总高度超过可用高度，面板沿用已有
 * 的“纵向可滚动”设置（LV_DIR_VER），上下拖动即可看到后面的模式，滚动条
 * 保持隐藏。
 * 拍照由可插拔扩展模块提供，其按钮固定在表尾（永远显示在最后一个）；
 * 新增内置模式必须追加在拍照之前，不能插到拍照后面。
 * 拍照按钮默认隐藏，只有摄像头模块检测成功后才参与布局（LVGL flex
 * 会跳过 HIDDEN 对象，不会留下空位）。
 * 时钟模式的图标用基础图形绘制白色表盘 + 两根指针（与设置页“时钟”
 * 入口一致），同样不依赖内置符号字库是否收录时钟字符。
 * DSH 监控使用矢量电脑显示器图标（白色描边屏幕/底座，屏幕内绘制“AI”
 * 字样），与时钟/拍照一样不依赖额外字体图标。
 *
 * 动画：面板从屏幕左侧外滑入/滑出，渐慢曲线。
 * 遮罩（包括静态调暗）已全部移除：原来的整屏遮罩既做 opacity 动画，
 * 又会在每次展开时把整屏压暗；两者都会让 LVGL 对全屏做额外的重绘/
 * 混合，在模式切换和音频解码同时进行时明显加重掉帧。现在只保留一个
 * 全透明命中层处理“点击空白收起”，视觉上不再有任何遮罩；面板滑出
 * 结束后命中层立即隐藏。
 */

#include "ui_mode_panel.h"

static lv_obj_t *s_overlay = NULL; /**< 全屏透明命中层，用于点击空白区域收起 */
static lv_obj_t *s_panel   = NULL; /**< 左侧面板容器 */
static bool s_visible = false;
static ui_mode_switch_cb_t s_switch_cb = NULL;
static lv_obj_t *s_buttons[UI_MODE_MAX];
/* 拍照入口默认隐藏，只有 camera_module 识别到 OV5647 后才会打开。
 * 其余入口保持原有行为。 */
static bool s_available[UI_MODE_MAX] = {
    [UI_MODE_MUSIC] = true,
    [UI_MODE_VIDEO] = true,
    [UI_MODE_IMAGE] = true,
    [UI_MODE_EBOOK] = true,
    [UI_MODE_USB_AUDIO] = true,
    [UI_MODE_CAMERA] = false,
    [UI_MODE_CLOCK] = true,
    [UI_MODE_DSH] = true,
};

/** 模式按钮图标的来源。内置符号字体没有相机字符，需要单独绘制。 */
typedef enum {
    MODE_ICON_SYMBOL,  /**< LVGL 内置 FontAwesome 符号（LV_SYMBOL_*） */
    MODE_ICON_CAMERA,  /**< 用 ui_camera_icon_create() 画出的矢量图标 */
    MODE_ICON_CLOCK,   /**< 用 ui_clock_icon_create() 画出的矢量表盘 */
    MODE_ICON_DSH,     /**< 用 ui_dsh_icon_create() 画出的显示器 + AI 图标 */
} mode_icon_t;

/** 模式信息表：符号 + 模式枚举 + 图标来源 */
static const struct {
    const char *symbol;
    ui_mode_t   mode;
    mode_icon_t icon;
} s_modes[] = {
    { LV_SYMBOL_AUDIO,  UI_MODE_MUSIC,     MODE_ICON_SYMBOL },  /* 音乐 */
    { LV_SYMBOL_VIDEO,  UI_MODE_VIDEO,     MODE_ICON_SYMBOL },  /* 视频 */
    { LV_SYMBOL_IMAGE,  UI_MODE_IMAGE,     MODE_ICON_SYMBOL },  /* 图片 */
    { LV_SYMBOL_FILE,   UI_MODE_EBOOK,     MODE_ICON_SYMBOL },  /* 电子书 */
    /* USB 声卡：内置符号表已包含 USB 字符（0xF287，montserrat_24/48
     * 都有），直接复用，不需要额外字库或图形绘制。 */
    { LV_SYMBOL_USB,    UI_MODE_USB_AUDIO, MODE_ICON_SYMBOL },  /* USB 声卡 */
    /* 时钟：不依赖符号字体，绘制 40px 白色描边圆形表盘 + 指针，
     * 与设置页“时钟”入口的矢量表盘保持一致的视觉语言。 */
    { NULL,             UI_MODE_CLOCK,     MODE_ICON_CLOCK },   /* 时钟 */
    /* DSH 监控：显示器轮廓 + 屏幕内“AI”字样，矢量绘制，不依赖符号字体。 */
    { NULL,             UI_MODE_DSH,       MODE_ICON_DSH },     /* DSH 监控 */
    /* 拍照：由可插拔扩展模块提供，固定排在模式表最后一项。内置字体没有
     * 相机字符，改用白色描边的矢量图标；symbol 字段不使用，保持 NULL
     * 以免被误当成字体符号。新增内置模式必须插在本项之前。 */
    { NULL,             UI_MODE_CAMERA,    MODE_ICON_CAMERA },  /* 拍照（固定表尾） */
};
#define MODE_COUNT (sizeof(s_modes) / sizeof(s_modes[0]))

/**
 * @brief 绘制“时钟”模式按钮图标：白色描边圆形表盘 + 两根指针。
 *
 * 与设置页“时钟”入口（ui_settings.c）使用相同的几何：40x40 圆盘、
 * 3px 白色边框、内部 34x34 线条坐标 (17,6)->(17,17)->(26,22)。
 * 整个图标（包括 line 子对象）均不可触碰，点击交给父模式按钮。
 *
 * @param parent 父对象（模式按钮）
 * @return 40x40 图标对象
 */
static lv_obj_t *ui_clock_icon_create(lv_obj_t *parent)
{
    lv_obj_t *dial = lv_obj_create(parent);
    lv_obj_set_size(dial, 40, 40);
    lv_obj_set_style_radius(dial, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(dial, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(dial, UI_COLOR_TEXT, 0);
    lv_obj_set_style_border_width(dial, 3, 0);
    lv_obj_set_style_pad_all(dial, 0, 0);
    lv_obj_remove_flag(dial, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    static const lv_point_precise_t hands[] = {{17, 6}, {17, 17}, {26, 22}};
    lv_obj_t *line = lv_line_create(dial);
    lv_line_set_points(line, hands, 3);
    lv_obj_set_style_line_color(line, UI_COLOR_TEXT, 0);
    lv_obj_set_style_line_width(line, 3, 0);
    lv_obj_set_style_line_rounded(line, true, 0);
    lv_obj_set_size(line, 34, 34);
    lv_obj_set_pos(line, 0, 0);
    lv_obj_remove_flag(line, LV_OBJ_FLAG_CLICKABLE);
    return dial;
}

/**
 * @brief 绘制“DSH 监控”模式按钮图标：电脑显示器 + 屏幕内“AI”字样。
 *
 * 40x36 的矢量图标：
 * - 屏幕 40x27，2px 白色描边圆角矩形，透明填充；
 * - 屏幕中央用内置 Montserrat 14 字体绘制白色“AI”；
 * - 下方 8x5 支架和 24x3 底座，白色实心。
 * 所有子对象（含 AI 标签）均不接触摸，点击交给父模式按钮；与时钟/拍照
 * 图标保持相同的白色描边视觉语言，不依赖外部字体图标。
 *
 * @param parent 父对象（模式按钮）
 * @return 40x36 图标容器
 */
static lv_obj_t *ui_dsh_icon_create(lv_obj_t *parent)
{
    lv_obj_t *icon = lv_obj_create(parent);
    lv_obj_set_size(icon, 40, 36);
    lv_obj_set_style_bg_opa(icon, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(icon, 0, 0);
    lv_obj_set_style_pad_all(icon, 0, 0);
    lv_obj_remove_flag(icon, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    /* 显示器屏幕：白色描边，内部透明，屏幕中央绘制 AI 字样。 */
    lv_obj_t *screen = lv_obj_create(icon);
    lv_obj_set_size(screen, 40, 27);
    lv_obj_set_pos(screen, 0, 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(screen, UI_COLOR_TEXT, 0);
    lv_obj_set_style_border_width(screen, 2, 0);
    lv_obj_set_style_radius(screen, 4, 0);
    lv_obj_set_style_pad_all(screen, 0, 0);
    lv_obj_remove_flag(screen,
                       LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *ai = lv_label_create(screen);
    lv_label_set_text(ai, "AI");
    lv_obj_set_style_text_color(ai, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(ai, &lv_font_montserrat_14, 0);
    lv_obj_center(ai);
    lv_obj_remove_flag(ai, LV_OBJ_FLAG_CLICKABLE);

    /* 支架与底座：白色实心，形成完整的电脑显示器轮廓。 */
    lv_obj_t *neck = lv_obj_create(icon);
    lv_obj_remove_style_all(neck);
    lv_obj_set_size(neck, 8, 5);
    lv_obj_set_pos(neck, 16, 27);
    lv_obj_set_style_bg_color(neck, UI_COLOR_TEXT, 0);
    lv_obj_set_style_bg_opa(neck, LV_OPA_COVER, 0);
    lv_obj_remove_flag(neck,
                       LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *base = lv_obj_create(icon);
    lv_obj_remove_style_all(base);
    lv_obj_set_size(base, 24, 3);
    lv_obj_set_pos(base, 8, 32);
    lv_obj_set_style_bg_color(base, UI_COLOR_TEXT, 0);
    lv_obj_set_style_bg_opa(base, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(base, 1, 0);
    lv_obj_remove_flag(base,
                       LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    return icon;
}

/**
 * @brief 命中层点击回调 —— 点击面板外区域收起面板
 */
static void overlay_click_cb(lv_event_t *e)
{
    (void)e;
    ui_mode_panel_hide();
}

/**
 * @brief 模式按钮点击回调 —— 通知 ui_manager 切换模式
 */
static void mode_btn_cb(lv_event_t *e)
{
    ui_mode_t mode = (ui_mode_t)(uintptr_t)lv_event_get_user_data(e);
    if (s_switch_cb) s_switch_cb(mode);
    ui_mode_panel_hide();
}

/**
 * @brief 创建模式切换栏
 *
 * 面板宽度 UI_MODE_PANEL_WIDTH (屏幕宽 1/4)，全屏高度。
 * 按钮尺寸 80x80，圆角 16px，纵向间距 12px。
 * 修改按钮尺寸 / 间距会影响面板内按钮排列密度。
 *
 * @param parent 父对象
 */
void ui_mode_panel_create(lv_obj_t *parent)
{
    /* ---- 全屏透明命中层 ----
     * 不再绘制黑色遮罩：背景完全透明，只保留 CLICKABLE 的整屏区域，
     * 让“点击面板外收起”行为不变。 */
    s_overlay = lv_obj_create(parent);
    lv_obj_set_size(s_overlay, UI_HOR_RES, UI_VER_RES);
    lv_obj_align(s_overlay, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_overlay, 0, 0);
    lv_obj_remove_flag(s_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_overlay, overlay_click_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);

    /* ---- 左侧面板 ---- */
    s_panel = lv_obj_create(parent);
    lv_obj_set_size(s_panel, UI_MODE_PANEL_WIDTH, UI_VER_RES);
    /* 初始位置在屏幕左侧外 */
    lv_obj_set_pos(s_panel, -(int32_t)UI_MODE_PANEL_WIDTH, 0);
    lv_obj_set_style_bg_color(s_panel, UI_PANEL_BG_COLOR, 0);
    lv_obj_set_style_bg_opa(s_panel, UI_PANEL_BG_OPA, 0);
    lv_obj_set_style_border_width(s_panel, 0, 0);
    lv_obj_set_style_radius(s_panel, 0, 0);
    lv_obj_set_style_pad_top(s_panel, UI_STATUSBAR_HEIGHT + 20, 0);
    lv_obj_set_style_pad_bottom(s_panel, 20, 0);
    lv_obj_set_style_pad_left(s_panel, 10, 0);
    lv_obj_set_style_pad_right(s_panel, 10, 0);
    lv_obj_set_flex_flow(s_panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_panel, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    /* 按钮纵向间距 12px，增大使按钮排列更稀疏 */
    lv_obj_set_style_pad_row(s_panel, 12, 0);
    /* 允许上下滚动（模式较多时） */
    lv_obj_add_flag(s_panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_panel, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_panel, LV_SCROLLBAR_MODE_OFF);

    /* ---- 创建模式按钮 ---- */
    for (size_t i = 0; i < MODE_COUNT; i++) {
        lv_obj_t *btn = lv_obj_create(s_panel);
        /* 按钮尺寸 80x80，修改此值改变按钮大小 */
        lv_obj_set_size(btn, 80, 80);
        /* 圆角 16px，增大使按钮更圆润 */
        lv_obj_set_style_radius(btn, 16, 0);
        lv_obj_set_style_bg_color(btn, UI_COLOR_CONTROL_BG, 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(btn, 0, 0);
        lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
        /* 按下时统一提亮并显示白色描边，松开自动恢复。 */
        ui_apply_pressed_style(btn);
        /* 自定义 lv_obj 模式按钮：纳入按钮点击触觉反馈。 */
        ui_haptic_button_mark(btn);

        /* 图标跟随按钮居中：字体符号用 label，拍照/时钟模式用矢量图标。
         * 各种方式占用同一个 80x80 触摸区，按钮尺寸、间距、按下反馈
         * 和点击回调完全一致。 */
        if (s_modes[i].icon == MODE_ICON_CAMERA) {
            lv_obj_center(ui_camera_icon_create(btn, 40));
        } else if (s_modes[i].icon == MODE_ICON_CLOCK) {
            lv_obj_center(ui_clock_icon_create(btn));
        } else if (s_modes[i].icon == MODE_ICON_DSH) {
            lv_obj_center(ui_dsh_icon_create(btn));
        } else {
            lv_obj_t *lbl = lv_label_create(btn);
            lv_label_set_text(lbl, s_modes[i].symbol);
            lv_obj_set_style_text_color(lbl, UI_COLOR_TEXT, 0);
            lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, 0);
            lv_obj_center(lbl);
        }

        lv_obj_add_event_cb(btn, mode_btn_cb, LV_EVENT_CLICKED,
                            (void *)(uintptr_t)s_modes[i].mode);
        s_buttons[s_modes[i].mode] = btn;
        if (!s_available[s_modes[i].mode]) lv_obj_add_flag(btn, LV_OBJ_FLAG_HIDDEN);
    }

    lv_obj_add_flag(s_panel, LV_OBJ_FLAG_HIDDEN);
    s_visible = false;
}

/** @brief 面板滑入/滑出动画 X 坐标执行回调 */
static void panel_anim_x_cb(void *obj, int32_t v)
{
    lv_obj_set_x((lv_obj_t *)obj, v);
}

/** @brief 面板隐藏动画完成回调：面板滑出后才隐藏全屏命中层。 */
static void panel_hide_ready(lv_anim_t *a)
{
    (void)a;
    lv_obj_add_flag(s_panel, LV_OBJ_FLAG_HIDDEN);
    /* 命中层本身不绘制任何像素，面板滑出完成后立即隐藏即可。 */
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);
    s_visible = false;
}

/**
 * @brief 展开模式切换栏（从左侧滑入）
 */
void ui_mode_panel_show(void)
{
    if (!s_panel || s_visible) return;

    lv_obj_remove_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);
    /* 命中层始终完全透明，不绘制遮罩、也不启动 opacity 动画；只负责
     * 让面板外的空白区域点击收起。 */
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_TRANSP, 0);
    lv_obj_move_foreground(s_overlay);
    lv_obj_remove_flag(s_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_panel);

    /* 只保留面板滑入动画；全透明命中层不参与动画。 */
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_panel);
    lv_anim_set_values(&a, -(int32_t)UI_MODE_PANEL_WIDTH, 0);
    lv_anim_set_duration(&a, UI_ANIM_DURATION_MS);
    lv_anim_set_path_cb(&a, UI_ANIM_PATH);
    lv_anim_set_exec_cb(&a, panel_anim_x_cb);
    lv_anim_start(&a);

    s_visible = true;
}

/**
 * @brief 收起模式切换栏（向左侧滑出）
 */
void ui_mode_panel_hide(void)
{
    if (!s_panel || !s_visible) return;

    /* 只做面板滑出；全透明命中层保持到面板滑出完成，再由完成回调
     * 立即隐藏，不再启动任何整屏淡出或混合。 */
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_panel);
    lv_anim_set_values(&a, 0, -(int32_t)UI_MODE_PANEL_WIDTH);
    lv_anim_set_duration(&a, UI_ANIM_DURATION_MS);
    lv_anim_set_path_cb(&a, UI_ANIM_PATH);
    lv_anim_set_exec_cb(&a, panel_anim_x_cb);
    lv_anim_set_completed_cb(&a, panel_hide_ready);
    lv_anim_start(&a);
}

/**
 * @brief 查询面板是否展开
 * @return true=已展开
 */
bool ui_mode_panel_is_visible(void)
{
    return s_visible;
}

/**
 * @brief 注册模式切换回调
 * @param cb 回调函数
 */
void ui_mode_panel_set_callback(ui_mode_switch_cb_t cb)
{
    s_switch_cb = cb;
}

void ui_mode_panel_set_available(ui_mode_t mode, bool available)
{
    if (mode >= UI_MODE_MAX) return;
    s_available[mode] = available;
    lv_obj_t *btn = s_buttons[mode];
    if (!btn) return;
    if (available) {
        lv_obj_remove_flag(btn, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_clear_state(btn, LV_STATE_PRESSED);
        lv_obj_add_flag(btn, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_panel && s_visible) {
        lv_obj_update_layout(s_panel);
        lv_obj_invalidate(s_panel);
    }
}

bool ui_mode_panel_is_available(ui_mode_t mode)
{
    return mode < UI_MODE_MAX && s_available[mode];
}
