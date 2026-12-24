/* DSH 监控页面回归：真实 LVGL + 生产 ui_dsh_monitor.c / ui_common.c。
 *
 * 覆盖：
 *   - 页面深色不透明背景、EVENT_BUBBLE、默认隐藏；
 *   - 顶部会话标题、中部可上下滚动的逐行状态列表（18px 全字库）、底部
 *     84px 白色圆形停止键（内部 28x22 黑色圆角矩形）；
 *   - 逐行状态格式化、滚动与“底部自动跟随/上滑保持位置”；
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
    lv_obj_t *status_list = lv_obj_get_child(page, 1);
    lv_obj_t *stop = lv_obj_get_child(page, 2);
    assert(lv_obj_check_type(title, &lv_label_class));
    assert(lv_obj_check_type(status_list, &lv_obj_class));
    assert(lv_obj_get_child_count(status_list) == 1);
    lv_obj_t *status = lv_obj_get_child(status_list, 0);
    assert(lv_obj_check_type(status, &lv_label_class));
    assert(!strcmp(lv_label_get_text(title), "未连接"));
    assert(!strcmp(lv_label_get_text(status), "等待连接"));
    assert(lv_obj_get_style_text_font(title, 0) == ui_font_18());
    assert(lv_obj_get_style_text_font(status, 0) == ui_font_18());
    assert(lv_obj_get_width(status_list) == 400 &&
           lv_obj_get_height(status_list) == 242);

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
    lv_area_t area, page_area, stop_area, list_area;
    lv_obj_get_coords(page, &page_area);
    lv_obj_get_coords(stop, &stop_area);
    assert(stop_area.x1 + stop_area.x2 == UI_HOR_RES - 1); /* 底部水平居中 */
    assert(stop_area.y2 == UI_VER_RES - 1 - 34);           /* 底部留 34px */
    /* 标题在状态栏下方；状态列表位于标题与停止键之间且不重叠。 */
    lv_obj_get_coords(title, &area);
    assert(area.y1 >= UI_STATUSBAR_HEIGHT);
    lv_obj_get_coords(status_list, &list_area);
    assert(area.y2 < list_area.y1);
    assert(list_area.y2 < stop_area.y1);
    assert(list_area.x1 + list_area.x2 == UI_HOR_RES - 1); /* 水平居中 */

    ui_dsh_monitor_set_action_callback(on_action);
    ui_dsh_monitor_set_session_title("修复构建脚本");
    ui_dsh_monitor_set_task_status("运行命令");
    assert(!strcmp(lv_label_get_text(title), "修复构建脚本"));
    assert(!strcmp(lv_label_get_text(status), "运行命令"));
    ui_dsh_monitor_set_session_title(NULL);
    ui_dsh_monitor_set_task_status("");
    assert(!strcmp(lv_label_get_text(title), "未连接"));
    assert(!strcmp(lv_label_get_text(status), "等待连接"));

    /* 逐行状态列表：格式化、显示、原地更新与隐藏。 */
    ui_dsh_monitor_set_task_status("运行命令");
    ui_dsh_item_t demo[5] = {
        { .kind = "user", .title = "用户", .text = "修复构建脚本" },
        { .kind = "command", .title = "pwsh", .text = "npm test",
          .state = "running" },
        { .kind = "command", .title = "edit_file", .text = "main.c",
          .state = "failed", .result = "permission denied" },
        { .kind = "assistant", .title = "DSH", .text = "已定位问题" },
        { .kind = "notice", .title = "状态", .text = "提示内容" },
    };
    ui_dsh_monitor_set_status_items(demo, 5);
    lv_obj_update_layout(status_list);
    assert(lv_obj_get_child_count(status_list) == 6);
    assert(!strcmp(lv_label_get_text(status), "运行命令"));
    assert(lv_obj_get_style_text_align(status, 0) == LV_TEXT_ALIGN_LEFT);
    lv_obj_t *r1 = lv_obj_get_child(status_list, 1);
    lv_obj_t *r2 = lv_obj_get_child(status_list, 2);
    lv_obj_t *r3 = lv_obj_get_child(status_list, 3);
    lv_obj_t *r4 = lv_obj_get_child(status_list, 4);
    lv_obj_t *r5 = lv_obj_get_child(status_list, 5);
    assert(!lv_obj_has_flag(r1, LV_OBJ_FLAG_HIDDEN));
    assert(!strcmp(lv_label_get_text(r1), "用户：修复构建脚本"));
    assert(!strcmp(lv_label_get_text(r2), "运行中 pwsh：npm test"));
    assert(!strcmp(lv_label_get_text(r3),
                   "失败 edit_file：main.c  |  结果：permission denied"));
    assert(!strcmp(lv_label_get_text(r4), "DSH：已定位问题"));
    assert(!strcmp(lv_label_get_text(r5), "状态：提示内容"));
    assert(lv_obj_get_style_text_font(r1, 0) == ui_font_18());
    assert(lv_color_eq(lv_obj_get_style_text_color(r1, 0),
                       UI_COLOR_TEXT_SECONDARY));

    /* 同一项目状态更新只改文本，不复用其它行对象。 */
    demo[1].state = "done";
    lv_obj_t *r2_before = r2;
    ui_dsh_monitor_set_status_items(demo, 5);
    lv_obj_update_layout(status_list);
    r2 = lv_obj_get_child(status_list, 2);
    assert(r2 == r2_before);
    assert(!strcmp(lv_label_get_text(r2), "已完成 pwsh：npm test"));

    /* 超过可视高度时可滚动；首次/位于底部时自动跟随最新一行。 */
    ui_dsh_item_t many[25];
    memset(many, 0, sizeof(many));
    for (size_t i = 0; i < 25; ++i) {
        many[i].kind = "command";
        many[i].title = "pwsh";
        many[i].text = (i == 24) ? "最新一行" : "历史命令";
        many[i].state = "done";
    }
    ui_dsh_monitor_set_status_items(many, 24);
    lv_obj_update_layout(status_list);
    assert(lv_obj_get_scroll_bottom(status_list) > 0);
    assert(lv_obj_get_scroll_y(status_list) > 0);
    assert(lv_obj_get_scroll_bottom(status_list) <= 2);

    /* 用户上滑到顶部后追加新条目：保持原滚动位置，不强制跳到底部。 */
    lv_obj_scroll_to_y(status_list, 0, LV_ANIM_OFF);
    lv_obj_update_layout(status_list);
    assert(lv_obj_get_scroll_y(status_list) == 0);
    ui_dsh_monitor_set_status_items(many, 25);
    lv_obj_update_layout(status_list);
    assert(lv_obj_get_scroll_y(status_list) == 0);
    lv_obj_t *r25 = lv_obj_get_child(status_list, 25);
    assert(!lv_obj_has_flag(r25, LV_OBJ_FLAG_HIDDEN));
    assert(strstr(lv_label_get_text(r25), "最新一行"));

    /* 回到列表底部后更新：继续自动跟随底部最新内容。 */
    lv_obj_scroll_to_y(status_list, LV_COORD_MAX, LV_ANIM_OFF);
    lv_obj_update_layout(status_list);
    assert(lv_obj_get_scroll_bottom(status_list) <= 2);
    many[24].text = "更新后的最新行";
    ui_dsh_monitor_set_status_items(many, 25);
    lv_obj_update_layout(status_list);
    assert(lv_obj_get_scroll_bottom(status_list) <= 2);
    assert(strstr(lv_label_get_text(r25), "更新后的最新行"));

    /* 清空项目后只保留居中的总体状态，隐藏全部项目行。 */
    ui_dsh_monitor_set_status_items(NULL, 0);
    lv_obj_update_layout(status_list);
    int visible_children = 0;
    for (uint32_t i = 0; i < lv_obj_get_child_count(status_list); ++i) {
        if (!lv_obj_has_flag(lv_obj_get_child(status_list, (int32_t)i),
                             LV_OBJ_FLAG_HIDDEN))
            visible_children++;
    }
    assert(visible_children == 1);
    assert(lv_obj_get_style_text_align(status, 0) == LV_TEXT_ALIGN_CENTER);
    assert(lv_obj_get_scroll_y(status_list) == 0);
    assert(!strcmp(lv_label_get_text(status), "运行命令"));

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

    /* 停止键启用/禁用与配对确认弹窗（电脑名称 + 来源 IP，同意/拒绝）。 */
    ui_dsh_monitor_set_stop_enabled(false);
    unsigned before_stop = stop_count;
    lv_obj_send_event(stop, LV_EVENT_CLICKED, NULL);
    assert(stop_count == before_stop);
    assert(lv_obj_has_state(stop, LV_STATE_DISABLED));
    ui_dsh_monitor_set_stop_enabled(true);
    lv_obj_send_event(stop, LV_EVENT_CLICKED, NULL);
    assert(stop_count == before_stop + 1);

    assert(!ui_dsh_monitor_is_pair_request_visible());
    ui_dsh_monitor_show_pair_request("DESKTOP-PC", "192.168.1.20");
    lv_obj_update_layout(lv_layer_top());
    assert(ui_dsh_monitor_is_pair_request_visible());
    lv_obj_t *pair_overlay = NULL;
    for (uint32_t i = 0; i < lv_obj_get_child_count(lv_layer_top()); ++i) {
        lv_obj_t *child = lv_obj_get_child(lv_layer_top(), (int32_t)i);
        if (!lv_obj_has_flag(child, LV_OBJ_FLAG_HIDDEN) &&
            lv_obj_get_width(child) == UI_HOR_RES &&
            lv_obj_get_height(child) == UI_VER_RES)
            pair_overlay = child;
    }
    assert(pair_overlay);
    lv_obj_t *pair_card = lv_obj_get_child(pair_overlay, 0);
    assert(lv_obj_get_width(pair_card) == 382 &&
           lv_obj_get_height(pair_card) == 204);
    lv_obj_t *pair_pc = lv_obj_get_child(pair_card, 1);
    lv_obj_t *pair_ip = lv_obj_get_child(pair_card, 2);
    lv_obj_t *pair_accept = lv_obj_get_child(pair_card, 3);
    lv_obj_t *pair_deny = lv_obj_get_child(pair_card, 4);
    assert(strstr(lv_label_get_text(pair_pc), "DESKTOP-PC"));
    assert(strstr(lv_label_get_text(pair_ip), "192.168.1.20"));
    lv_obj_send_event(pair_accept, LV_EVENT_CLICKED, NULL);
    assert(last_action == UI_DSH_ACTION_PAIR_ACCEPT);
    assert(lv_obj_has_state(pair_accept, LV_STATE_DISABLED));
    assert(lv_obj_has_state(pair_deny, LV_STATE_DISABLED));
    ui_dsh_monitor_hide_pair_request();
    assert(!ui_dsh_monitor_is_pair_request_visible());
    ui_dsh_monitor_show_pair_request("PC-2", "10.0.0.5");
    lv_obj_send_event(pair_deny, LV_EVENT_CLICKED, NULL);
    assert(last_action == UI_DSH_ACTION_PAIR_DENY);
    ui_dsh_monitor_close_for_lock();
    assert(!ui_dsh_monitor_is_pair_request_visible());

    lv_deinit();
    puts("ALL DSH MONITOR UI TESTS PASSED");
    return 0;
}
