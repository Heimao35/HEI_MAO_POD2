/* DSH 监控页面回归：真实 LVGL + 生产 ui_dsh_monitor.c / ui_common.c。
 *
 * 覆盖：
 *   - 页面深色不透明背景、EVENT_BUBBLE、默认隐藏；
 *   - 顶部会话标题、中央任务状态（18px 全字库）、底部 84px 白色圆形
 *     停止键（内部 28x22 黑色圆角矩形）；
 *   - 停止键点击回调；
 *   - 审批弹窗位于 lv_layer_top、全屏 60% 黑色遮罩、底部 382x236 深色
 *     卡片（与关机/配网弹窗同配色/圆角/边框/按键样式）；字段显示、
 *     按钮点击后禁用与回调、隐藏/模式离开/锁屏清理。
 * 不访问网络、TLS、SD、Flash 或物理显示。 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../../main/ui/ui_common.c"
#include "../../main/ui/ui_dsh_monitor.c"

const lv_font_t *ui_font_18(void) { return &lv_font_montserrat_18; }
const lv_font_t *ui_font_22(void) { return &lv_font_montserrat_22; }

static unsigned stop_count, allow_count, deny_count;
static ui_dsh_action_t last_action;

static void on_action(ui_dsh_action_t action)
{
    last_action = action;
    if (action == UI_DSH_ACTION_STOP) ++stop_count;
    else if (action == UI_DSH_ACTION_ALLOW) ++allow_count;
    else if (action == UI_DSH_ACTION_DENY) ++deny_count;
}

static void flush(lv_display_t *display, const lv_area_t *area, uint8_t *pixels)
{
    (void)area;
    (void)pixels;
    lv_display_flush_ready(display);
}

int main(void)
{
    lv_init();
    lv_display_t *display = lv_display_create(UI_HOR_RES, UI_VER_RES);
    static uint8_t pixels[UI_HOR_RES * 20 * 2];
    lv_display_set_buffers(display, pixels, NULL, sizeof(pixels),
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, flush);

    ui_dsh_monitor_create(lv_screen_active());
    lv_obj_t *page = ui_dsh_monitor_get_page();
    assert(page);
    assert(lv_obj_get_style_bg_opa(page, 0) == LV_OPA_COVER);
    assert(lv_color_eq(lv_obj_get_style_bg_color(page, 0), UI_COLOR_PAGE_BG));
    assert(lv_obj_has_flag(page, LV_OBJ_FLAG_EVENT_BUBBLE));
    assert(lv_obj_has_flag(page, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_get_child_count(page) == 3);

    lv_obj_t *title = lv_obj_get_child(page, 0);
    lv_obj_t *status = lv_obj_get_child(page, 1);
    lv_obj_t *stop = lv_obj_get_child(page, 2);
    assert(lv_obj_check_type(title, &lv_label_class));
    assert(lv_obj_check_type(status, &lv_label_class));
    assert(!strcmp(lv_label_get_text(title), "未连接"));
    assert(!strcmp(lv_label_get_text(status), "等待连接"));
    assert(lv_obj_get_style_text_font(title, 0) == ui_font_18());
    assert(lv_obj_get_style_text_font(status, 0) == ui_font_18());

    /* 停止键：84px 白底圆形，按下反馈浅灰；内部 28x22 黑色圆角矩形；
     * 自定义按钮纳入触觉标记，子对象不拦截点击。 */
    assert(lv_obj_get_width(stop) == 84 && lv_obj_get_height(stop) == 84);
    assert(lv_obj_get_style_radius(stop, 0) == LV_RADIUS_CIRCLE);
    assert(lv_obj_get_style_bg_opa(stop, 0) == LV_OPA_COVER);
    assert(lv_color_eq(lv_obj_get_style_bg_color(stop, 0), lv_color_white()));
    assert(lv_obj_get_style_border_width(stop, 0) == 0);
    assert(lv_obj_has_flag(stop, LV_OBJ_FLAG_CLICKABLE));
    assert(lv_obj_has_flag(stop, LV_OBJ_FLAG_USER_1));
    assert(lv_obj_get_child_count(stop) == 1);
    lv_obj_t *stop_icon = lv_obj_get_child(stop, 0);
    assert(lv_obj_get_width(stop_icon) == 28 && lv_obj_get_height(stop_icon) == 22);
    assert(lv_obj_get_style_radius(stop_icon, 0) == 6);
    assert(lv_color_eq(lv_obj_get_style_bg_color(stop_icon, 0), lv_color_black()));
    assert(!lv_obj_has_flag(stop_icon, LV_OBJ_FLAG_CLICKABLE));

    lv_obj_remove_flag(page, LV_OBJ_FLAG_HIDDEN);
    lv_obj_update_layout(lv_screen_active());
    lv_area_t area, page_area, stop_area;
    lv_obj_get_coords(page, &page_area);
    lv_obj_get_coords(stop, &stop_area);
    assert(stop_area.x1 + stop_area.x2 == UI_HOR_RES - 1); /* 底部水平居中 */
    assert(stop_area.y2 == UI_VER_RES - 1 - 34);           /* 底部留 34px */
    /* 标题在状态栏下方；停止键不与状态文本重叠。 */
    lv_obj_get_coords(title, &area);
    assert(area.y1 >= UI_STATUSBAR_HEIGHT);
    lv_obj_get_coords(status, &area);
    assert(area.y2 < stop_area.y1);

    ui_dsh_monitor_set_action_callback(on_action);
    ui_dsh_monitor_set_session_title("修复构建脚本");
    ui_dsh_monitor_set_task_status("运行命令");
    assert(!strcmp(lv_label_get_text(title), "修复构建脚本"));
    assert(!strcmp(lv_label_get_text(status), "运行命令"));
    ui_dsh_monitor_set_session_title(NULL);
    ui_dsh_monitor_set_task_status("");
    assert(!strcmp(lv_label_get_text(title), "未连接"));
    assert(!strcmp(lv_label_get_text(status), "等待连接"));

    lv_obj_send_event(stop, LV_EVENT_CLICKED, NULL);
    assert(stop_count == 1 && last_action == UI_DSH_ACTION_STOP);

    /* 审批弹窗：首次显示时在 lv_layer_top 惰性创建。 */
    assert(!ui_dsh_monitor_is_approval_visible());
    ui_dsh_approval_t info = {
        .tool = "pwsh",
        .text = "npm test",
        .reason = "需要在工作区外运行测试",
        .cwd = "C:\\work\\project",
    };
    ui_dsh_monitor_show_approval(&info);
    lv_obj_update_layout(lv_layer_top());
    assert(ui_dsh_monitor_is_approval_visible());
    lv_obj_t *overlay = lv_obj_get_child(lv_layer_top(), 0);
    assert(overlay);
    assert(!lv_obj_has_flag(overlay, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_get_width(overlay) == UI_HOR_RES);
    assert(lv_obj_get_height(overlay) == UI_VER_RES);
    assert(lv_obj_get_style_bg_opa(overlay, 0) == LV_OPA_60);
    assert(lv_obj_has_flag(overlay, LV_OBJ_FLAG_CLICKABLE));
    assert(!lv_obj_has_flag(overlay, LV_OBJ_FLAG_SCROLLABLE));
    assert(!lv_obj_has_flag(overlay, LV_OBJ_FLAG_EVENT_BUBBLE));
    assert(!lv_obj_has_flag(overlay, LV_OBJ_FLAG_GESTURE_BUBBLE));
    assert(lv_obj_get_child_count(overlay) == 1);
    lv_obj_t *card = lv_obj_get_child(overlay, 0);
    assert(lv_obj_get_width(card) == 382 && lv_obj_get_height(card) == 236);
    assert(lv_obj_get_style_radius(card, 0) == 18);
    assert(lv_obj_get_style_border_width(card, 0) == 1);
    assert(lv_obj_get_style_bg_opa(card, 0) == LV_OPA_COVER);
    assert(lv_color_eq(lv_obj_get_style_bg_color(card, 0),
                       lv_color_hex(0x242424)));
    lv_obj_get_coords(card, &area);
    assert(area.x1 + area.x2 == UI_HOR_RES - 1); /* 底部水平居中 */
    assert(area.y2 == UI_VER_RES - 1 - 20);      /* 底部卡片贴近下沿 */
    /* 卡片覆盖停止键。 */
    assert(area.y1 <= stop_area.y1 && area.y2 >= stop_area.y2);
    assert(lv_obj_get_child_count(card) == 4);
    lv_obj_t *ap_title = lv_obj_get_child(card, 0);
    lv_obj_t *ap_scroll = lv_obj_get_child(card, 1);
    lv_obj_t *allow_btn = lv_obj_get_child(card, 2);
    lv_obj_t *deny_btn = lv_obj_get_child(card, 3);
    assert(!strcmp(lv_label_get_text(ap_title), "允许本次操作？"));
    assert(lv_obj_get_child_count(ap_scroll) == 4);
    lv_obj_t *tool_line = lv_obj_get_child(ap_scroll, 0);
    lv_obj_t *text_line = lv_obj_get_child(ap_scroll, 1);
    lv_obj_t *reason_line = lv_obj_get_child(ap_scroll, 2);
    lv_obj_t *cwd_line = lv_obj_get_child(ap_scroll, 3);
    assert(strstr(lv_label_get_text(tool_line), "pwsh"));
    assert(!strcmp(lv_label_get_text(text_line), "npm test"));
    assert(strstr(lv_label_get_text(reason_line), "需要在工作区外运行测试"));
    assert(strstr(lv_label_get_text(cwd_line), "C:\\work\\project"));
    assert(!strcmp(lv_label_get_text(lv_obj_get_child(allow_btn, 0)),
                   "允许本次"));
    assert(!strcmp(lv_label_get_text(lv_obj_get_child(deny_btn, 0)), "拒绝"));
    assert(lv_obj_get_width(allow_btn) == 166 && lv_obj_get_height(allow_btn) == 44);
    assert(lv_obj_get_width(deny_btn) == 166 && lv_obj_get_height(deny_btn) == 44);

    /* 点击允许后两个按键立即禁用，只回调一次。 */
    lv_obj_send_event(allow_btn, LV_EVENT_CLICKED, NULL);
    assert(allow_count == 1 && last_action == UI_DSH_ACTION_ALLOW);
    assert(lv_obj_has_state(allow_btn, LV_STATE_DISABLED));
    assert(lv_obj_has_state(deny_btn, LV_STATE_DISABLED));
    lv_obj_send_event(deny_btn, LV_EVENT_CLICKED, NULL);
    assert(deny_count == 0);

    /* 重新显示新审批会重置内容、启用按钮并回到顶部；空字段隐藏。 */
    ui_dsh_approval_t info2 = { .tool = "edit_file", .text = "main.c" };
    ui_dsh_monitor_show_approval(&info2);
    assert(!lv_obj_has_state(allow_btn, LV_STATE_DISABLED));
    assert(!lv_obj_has_state(deny_btn, LV_STATE_DISABLED));
    assert(lv_obj_has_flag(reason_line, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_has_flag(cwd_line, LV_OBJ_FLAG_HIDDEN));
    assert(!lv_obj_has_flag(text_line, LV_OBJ_FLAG_HIDDEN));
    lv_obj_send_event(deny_btn, LV_EVENT_CLICKED, NULL);
    assert(deny_count == 1 && last_action == UI_DSH_ACTION_DENY);

    /* 模式离开/锁屏都会隐藏顶层弹窗并重新启用按钮。 */
    ui_dsh_monitor_on_mode_leave();
    assert(!ui_dsh_monitor_is_approval_visible());
    assert(!lv_obj_has_state(allow_btn, LV_STATE_DISABLED));
    ui_dsh_monitor_show_approval(&info);
    assert(ui_dsh_monitor_is_approval_visible());
    ui_dsh_monitor_close_for_lock();
    assert(!ui_dsh_monitor_is_approval_visible());
    ui_dsh_monitor_hide_approval();
    assert(!ui_dsh_monitor_is_approval_visible());

    lv_deinit();
    puts("ALL DSH MONITOR UI TESTS PASSED");
    return 0;
}
