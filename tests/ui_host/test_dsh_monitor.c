/* DSH 监控页面回归：真实 LVGL + 生产 ui_dsh_monitor.c / ui_common.c。
 *
 * 覆盖：
 *   - 页面深色不透明背景、EVENT_BUBBLE、默认隐藏；
 *   - 顶部会话标题、总体状态行、固定窗口转录滚动区（11 个行标签）与
 *     底部 84px 白色圆形停止键；
 *   - 步骤行格式/耗时映射、本地 running 计时、省略提示、滚动与窗口刷新；
 *   - 最终回答按宽度折行、完整提交后显示、截断提示、滚到标题开头与
 *     用户上翻保持位置；
 *   - 审批弹窗与配对确认弹窗的布局、按钮禁用、回调与清理。
 * 不访问网络、SD、Flash 或物理显示。 */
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

static bool row_visible(lv_obj_t *layer, int index)
{
    lv_obj_t *row = lv_obj_get_child(layer, index);
    return row && !lv_obj_has_flag(row, LV_OBJ_FLAG_HIDDEN);
}

static const char *row_text(lv_obj_t *layer, int index)
{
    return lv_label_get_text(lv_obj_get_child(layer, index));
}

static void check_duration(uint32_t ms, const char *expected)
{
    char buf[24];
    format_duration(ms, buf, sizeof(buf));
    assert(!strcmp(buf, expected));
}

int main(void)
{
    lv_init();
    lv_display_t *display = lv_display_create(UI_HOR_RES, UI_VER_RES);
    static uint8_t pixels[UI_HOR_RES * 20 * 2];
    lv_display_set_buffers(display, pixels, NULL, sizeof(pixels),
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, flush);

    /* 耗时格式固定覆盖：秒/一位小数/分秒/时分。 */
    check_duration(0, "0.0s");
    check_duration(80, "0.0s");
    check_duration(100, "0.1s");
    check_duration(1200, "1.2s");
    check_duration(2000, "2s");
    check_duration(65000, "1m05s");
    check_duration(3720000, "1h02m");

    ui_dsh_monitor_create(lv_screen_active());
    lv_obj_t *page = ui_dsh_monitor_get_page();
    assert(page);
    assert(lv_obj_get_style_bg_opa(page, 0) == LV_OPA_COVER);
    assert(lv_color_eq(lv_obj_get_style_bg_color(page, 0), UI_COLOR_PAGE_BG));
    assert(lv_obj_has_flag(page, LV_OBJ_FLAG_EVENT_BUBBLE));
    assert(lv_obj_has_flag(page, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_get_child_count(page) == 5);

    lv_obj_t *title = lv_obj_get_child(page, 0);
    lv_obj_t *status = lv_obj_get_child(page, 1);
    lv_obj_t *list = lv_obj_get_child(page, 2);
    lv_obj_t *rows_layer = lv_obj_get_child(page, 3);
    lv_obj_t *stop = lv_obj_get_child(page, 4);
    assert(lv_obj_check_type(title, &lv_label_class));
    assert(lv_obj_check_type(status, &lv_label_class));
    assert(lv_obj_check_type(list, &lv_obj_class));
    assert(lv_obj_check_type(rows_layer, &lv_obj_class));
    assert(!strcmp(lv_label_get_text(title), "未连接"));
    assert(!strcmp(lv_label_get_text(status), "等待连接"));
    assert(lv_obj_get_style_text_font(title, 0) == ui_font_18());
    assert(lv_obj_get_style_text_font(status, 0) == ui_font_18());
    assert(lv_obj_get_width(status) == 400 && lv_obj_get_height(status) == 22);

    /* 滚动容器只承载滚动；固定 11 个行标签位于上层裁剪层且初始隐藏。 */
    assert(lv_obj_get_width(list) == 400 && lv_obj_get_height(list) == 226);
    assert(lv_obj_get_child_count(list) == 1); /* 透明撑高对象 */
    assert(lv_obj_get_width(rows_layer) == 392 &&
           lv_obj_get_height(rows_layer) == 220);
    assert(lv_obj_get_child_count(rows_layer) == DSH_VISIBLE_ROWS);
    for (int i = 0; i < (int)DSH_VISIBLE_ROWS; ++i) {
        lv_obj_t *row = lv_obj_get_child(rows_layer, i);
        assert(lv_obj_check_type(row, &lv_label_class));
        assert(lv_obj_get_width(row) == 392 && lv_obj_get_height(row) == 22);
        assert(lv_obj_get_style_text_font(row, 0) == ui_font_18());
        assert(lv_obj_has_flag(row, LV_OBJ_FLAG_HIDDEN));
    }
    assert(s_step_snap != NULL && s_ans_lines != NULL && s_ans_line_off != NULL);

    /* 停止键：84px 白底圆形，内部 28x22 黑色圆角矩形。 */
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

    lv_obj_remove_flag(page, LV_OBJ_FLAG_HIDDEN);
    lv_obj_update_layout(lv_screen_active());
    lv_area_t area, stop_area, list_area, rows_area, status_area;
    lv_obj_get_coords(stop, &stop_area);
    lv_obj_get_coords(list, &list_area);
    lv_obj_get_coords(rows_layer, &rows_area);
    lv_obj_get_coords(title, &area);
    lv_obj_get_coords(status, &status_area);
    assert(stop_area.x1 + stop_area.x2 == UI_HOR_RES - 1);
    assert(stop_area.y2 == UI_VER_RES - 1 - 34);
    assert(area.y1 >= UI_STATUSBAR_HEIGHT);
    assert(status_area.y1 > area.y2); /* 空转录时状态居中 */
    assert(status_area.y1 == 198);
    assert(list_area.x1 == 30 && list_area.x2 == 429);
    assert(list_area.y1 == 104 && list_area.y2 == 329);
    assert(list_area.y2 < stop_area.y1);
    assert(rows_area.x1 == 30 && rows_area.x2 == 421);
    assert(rows_area.y1 == 107 && rows_area.y2 == 326);
    assert(rows_area.y1 >= list_area.y1 && rows_area.y2 <= list_area.y2);

    ui_dsh_monitor_set_action_callback(on_action);
    ui_dsh_monitor_set_session_title("修复构建脚本");
    ui_dsh_monitor_set_task_status("运行命令");
    assert(!strcmp(lv_label_get_text(title), "修复构建脚本"));
    assert(!strcmp(lv_label_get_text(status), "运行命令"));
    ui_dsh_monitor_set_session_title(NULL);
    ui_dsh_monitor_set_task_status("");
    assert(!strcmp(lv_label_get_text(title), "未连接"));
    assert(!strcmp(lv_label_get_text(status), "等待连接"));

    /* ---- 步骤行：格式、颜色、更新与本地 running 计时 ---- */
    lv_tick_inc(1000); /* 固定一个非零 tick 基线 */
    ui_dsh_monitor_set_task_status("运行命令");
    ui_dsh_step_t steps[4] = {
        { .label = "思考", .state = UI_DSH_STEP_DONE, .duration_ms = 2400 },
        { .label = "运行命令", .state = UI_DSH_STEP_DONE, .duration_ms = 2000 },
        { .label = "思考", .state = UI_DSH_STEP_RUNNING, .duration_ms = 1200 },
        { .label = "读取文件", .state = UI_DSH_STEP_DONE, .duration_ms = 800 },
    };
    ui_dsh_monitor_set_turn_steps(steps, 4, 0);
    lv_obj_update_layout(lv_screen_active());
    lv_obj_get_coords(status, &status_area);
    assert(status_area.y1 == 82); /* 有内容时总体状态固定到标题下方 */
    assert(row_visible(rows_layer, 0) && row_visible(rows_layer, 3));
    assert(!row_visible(rows_layer, 4));
    assert(!strcmp(row_text(rows_layer, 0), "已完成 思考 2.4s"));
    assert(!strcmp(row_text(rows_layer, 1), "已完成 运行命令 2s"));
    assert(!strcmp(row_text(rows_layer, 2), "运行中 思考 1.2s"));
    assert(!strcmp(row_text(rows_layer, 3), "已完成 读取文件 0.8s"));
    assert(lv_color_eq(lv_obj_get_style_text_color(
                           lv_obj_get_child(rows_layer, 0), 0),
                       UI_COLOR_TEXT_SECONDARY));
    assert(lv_color_eq(lv_obj_get_style_text_color(
                           lv_obj_get_child(rows_layer, 2), 0),
                       UI_COLOR_TEXT));

    /* running 行在本地每 200ms 由定时器刷新，不需要后端更新。 */
    lv_tick_inc(300);
    refresh_visible_rows();
    assert(!strcmp(row_text(rows_layer, 2), "运行中 思考 1.5s"));
    steps[2].state = UI_DSH_STEP_DONE;
    steps[2].duration_ms = 1500;
    ui_dsh_monitor_set_turn_steps(steps, 4, 0);
    lv_obj_update_layout(lv_screen_active());
    assert(!strcmp(row_text(rows_layer, 2), "已完成 思考 1.5s"));
    assert(lv_color_eq(lv_obj_get_style_text_color(
                           lv_obj_get_child(rows_layer, 2), 0),
                       UI_COLOR_TEXT_SECONDARY));

    /* 省略提示显示在步骤顶部。 */
    ui_dsh_monitor_set_turn_steps(steps, 4, 12);
    lv_obj_update_layout(lv_screen_active());
    assert(!strcmp(row_text(rows_layer, 0), "已省略 12 个较早步骤"));
    assert(lv_color_eq(lv_obj_get_style_text_color(
                           lv_obj_get_child(rows_layer, 0), 0),
                       UI_COLOR_TEXT_MUTED));
    assert(!strcmp(row_text(rows_layer, 1), "已完成 思考 2.4s"));
    assert(!strcmp(row_text(rows_layer, 4), "已完成 读取文件 0.8s"));
    assert(!row_visible(rows_layer, 5));

    /* ---- 多步骤滚动：底部自动跟随，上翻后保持位置 ---- */
    ui_dsh_step_t many[32];
    memset(many, 0, sizeof(many));
    for (size_t i = 0; i < 32; ++i) {
        many[i].label = "运行命令";
        many[i].state = UI_DSH_STEP_DONE;
        many[i].duration_ms = 2000;
    }
    ui_dsh_monitor_set_turn_steps(many, 30, 0);
    lv_obj_update_layout(lv_screen_active());
    assert(lv_obj_get_scroll_bottom(list) > 0);
    assert(lv_obj_get_scroll_y(list) > 0);
    assert(lv_obj_get_scroll_bottom(list) <= 2);
    assert(row_visible(rows_layer, 0));
    assert(row_visible(rows_layer, 9)); /* 底部 10 个完整行 */
    assert(!row_visible(rows_layer, 10));

    lv_obj_scroll_to_y(list, 0, LV_ANIM_OFF);
    lv_obj_update_layout(list);
    assert(lv_obj_get_scroll_y(list) == 0);
    ui_dsh_monitor_set_turn_steps(many, 31, 0);
    lv_obj_update_layout(lv_screen_active());
    assert(lv_obj_get_scroll_y(list) == 0); /* 已上翻，不被强拉到底 */
    assert(!strcmp(row_text(rows_layer, 0), "已完成 运行命令 2s"));

    lv_obj_scroll_to_y(list, LV_COORD_MAX, LV_ANIM_OFF);
    lv_obj_update_layout(list);
    assert(lv_obj_get_scroll_bottom(list) <= 2);
    ui_dsh_monitor_set_turn_steps(many, 32, 0);
    lv_obj_update_layout(lv_screen_active());
    assert(lv_obj_get_scroll_bottom(list) <= 2); /* 位于底部时继续跟随 */
    assert(lv_obj_get_scroll_y(list) > 0);

    /* 清空步骤后窗口隐藏、滚动归零、总体状态恢复居中。 */
    ui_dsh_monitor_set_turn_steps(NULL, 0, 0);
    ui_dsh_monitor_set_final_answer(NULL, 0, false);
    lv_obj_update_layout(lv_screen_active());
    for (int i = 0; i < (int)DSH_VISIBLE_ROWS; ++i)
        assert(!row_visible(rows_layer, i));
    assert(lv_obj_get_scroll_y(list) == 0);
    lv_obj_get_coords(status, &status_area);
    assert(status_area.y1 == 198);

    /* ---- 最终回答：换行/空白保留、完整提交后显示、截断提示 ---- */
    ui_dsh_monitor_set_task_status("空闲");
    ui_dsh_monitor_set_turn_steps(steps, 4, 0);
    lv_obj_update_layout(lv_screen_active());
    const char *answer1 = "第一行\n\n  缩进 内容\n最后一行";
    ui_dsh_monitor_set_final_answer(answer1, strlen(answer1), false);
    lv_obj_update_layout(lv_screen_active());
    assert(s_answer_visible);
    assert(s_ans_line_count == 4);
    /* 9 行内容（4 步骤 + 标题 + 4 答案行）不足一屏，全部可见。 */
    assert(!strcmp(row_text(rows_layer, 4), "最终回答"));
    assert(lv_color_eq(lv_obj_get_style_text_color(
                           lv_obj_get_child(rows_layer, 4), 0),
                       UI_COLOR_TEXT));
    assert(!strcmp(row_text(rows_layer, 5), "第一行"));
    assert(row_visible(rows_layer, 6) && !strcmp(row_text(rows_layer, 6), ""));
    assert(!strcmp(row_text(rows_layer, 7), "  缩进 内容"));
    assert(!strcmp(row_text(rows_layer, 8), "最后一行"));
    assert(!row_visible(rows_layer, 9));

    ui_dsh_monitor_set_final_answer(answer1, strlen(answer1), true);
    lv_obj_update_layout(lv_screen_active());
    assert(row_visible(rows_layer, 9));
    assert(!strcmp(row_text(rows_layer, 9), "内容过长，已截断"));
    assert(lv_color_eq(lv_obj_get_style_text_color(
                           lv_obj_get_child(rows_layer, 9), 0),
                       UI_COLOR_TEXT_MUTED));

    ui_dsh_monitor_set_final_answer(NULL, 0, false);
    lv_obj_update_layout(lv_screen_active());
    assert(!s_answer_visible);
    assert(!row_visible(rows_layer, 4));

    /* ---- 长答案：折行、位于底部时滚到“最终回答”开头、上翻时保持 ---- */
    ui_dsh_step_t ten[10];
    memset(ten, 0, sizeof(ten));
    for (size_t i = 0; i < 10; ++i) {
        ten[i].label = "读取文件";
        ten[i].state = UI_DSH_STEP_DONE;
        ten[i].duration_ms = 800;
    }
    ui_dsh_monitor_set_turn_steps(ten, 10, 0);
    lv_obj_update_layout(lv_screen_active());
    static char long_answer[2048];
    size_t pos = 0;
    for (int i = 0; i < 30; ++i) {
        int n = snprintf(long_answer + pos, sizeof(long_answer) - pos,
                         "答案第%d行\n", i);
        assert(n > 0 && (size_t)n < sizeof(long_answer) - pos);
        pos += (size_t)n;
    }
    if (pos > 0) long_answer[pos - 1] = '\0'; /* 去末尾换行，保持 30 行 */
    ui_dsh_monitor_set_final_answer(long_answer, strlen(long_answer), false);
    lv_obj_update_layout(lv_screen_active());
    assert(s_answer_visible);
    assert(s_ans_line_count == 30);
    assert(lv_obj_get_scroll_y(list) == 10 * DSH_ROW_PITCH);
    assert(!strcmp(row_text(rows_layer, 0), "最终回答"));

    /* 用户上翻后替换答案：保持原滚动位置不跳到底部。 */
    lv_obj_scroll_to_y(list, 0, LV_ANIM_OFF);
    lv_obj_update_layout(list);
    assert(lv_obj_get_scroll_y(list) == 0);
    const char *answer2 = "用户上翻时的新答案\n第二行";
    ui_dsh_monitor_set_final_answer(answer2, strlen(answer2), false);
    lv_obj_update_layout(lv_screen_active());
    assert(lv_obj_get_scroll_y(list) == 0);
    assert(s_ans_line_count == 2);

    /* 无换行长 ASCII 行按字宽折行，折行后拼接内容不丢字符。 */
    ui_dsh_monitor_set_turn_steps(NULL, 0, 0);
    lv_obj_update_layout(lv_screen_active());
    static char ascii[101];
    memset(ascii, 'a', 100);
    ascii[100] = '\0';
    ui_dsh_monitor_set_final_answer(ascii, 100, false);
    lv_obj_update_layout(lv_screen_active());
    assert(s_ans_line_count >= 2);
    size_t total_chars = 0;
    for (size_t i = 0; i < s_ans_line_count; ++i) {
        const char *line = s_ans_lines + s_ans_line_off[i];
        size_t n = strlen(line);
        assert(n > 0);
        for (size_t k = 0; k < n; ++k) assert(line[k] == 'a');
        total_chars += n;
    }
    assert(total_chars == 100);
    assert(!strcmp(row_text(rows_layer, 0), "最终回答"));

    /* 清空后回到空转录居中状态。 */
    ui_dsh_monitor_set_final_answer(NULL, 0, false);
    ui_dsh_monitor_set_turn_steps(NULL, 0, 0);
    lv_obj_update_layout(lv_screen_active());
    assert(lv_obj_get_scroll_y(list) == 0);
    lv_obj_get_coords(status, &status_area);
    assert(status_area.y1 == 198);

    /* ---- 压力回归：256 步骤 + 16KiB 最终回答，多轮反复复用固定缓冲 ---- */
    static ui_dsh_step_t stress_steps[DSH_MAX_STEPS];
    static char stress_answer[DSH_FINAL_ANSWER_MAX + 1];
    for (int round = 0; round < 3; ++round) {
        ui_dsh_monitor_set_final_answer(NULL, 0, false);
        ui_dsh_monitor_set_turn_steps(NULL, 0, 0);
        lv_obj_update_layout(lv_screen_active());
        for (size_t i = 0; i < DSH_MAX_STEPS; ++i) {
            stress_steps[i].label = (i % 3 == 0) ? "思考" : "运行命令";
            stress_steps[i].state = (i + 1 == DSH_MAX_STEPS)
                                        ? UI_DSH_STEP_RUNNING
                                        : UI_DSH_STEP_DONE;
            stress_steps[i].duration_ms = 1000 + (uint32_t)i;
        }
        if (round == 0) {
            memset(stress_answer, 'a', DSH_FINAL_ANSWER_MAX);
        } else if (round == 1) {
            memset(stress_answer, '\n', DSH_FINAL_ANSWER_MAX);
        } else {
            for (size_t i = 0; i < DSH_FINAL_ANSWER_MAX; ++i)
                stress_answer[i] = (i % 120 == 119) ? '\n' : 'b';
        }
        stress_answer[DSH_FINAL_ANSWER_MAX] = '\0';
        ui_dsh_monitor_set_turn_steps(stress_steps, DSH_MAX_STEPS, 123);
        ui_dsh_monitor_set_final_answer(stress_answer, DSH_FINAL_ANSWER_MAX,
                                        round == 2);
        lv_obj_update_layout(lv_screen_active());
        assert(s_answer_visible);
        assert(s_ans_line_count > 0 &&
               s_ans_line_count <= DSH_ANS_MAX_LINES);
        assert(s_ans_pack_len <= DSH_ANS_PACK_MAX);
        assert(lv_obj_get_child_count(rows_layer) == DSH_VISIBLE_ROWS);
        assert(lv_obj_get_child_count(page) == 5);
        refresh_visible_rows();
        lv_obj_scroll_to_y(list, LV_COORD_MAX, LV_ANIM_OFF);
        lv_obj_update_layout(list);
        assert(lv_obj_get_scroll_bottom(list) <= 2);
        refresh_visible_rows();
        if (round == 2) {
            /* 最后一轮截断提示必须存在，且仍只使用固定 11 个行标签。 */
            assert(row_visible(rows_layer, 10) || row_visible(rows_layer, 9));
        }
    }
    ui_dsh_monitor_set_final_answer(NULL, 0, false);
    ui_dsh_monitor_set_turn_steps(NULL, 0, 0);
    lv_obj_update_layout(lv_screen_active());

    lv_obj_send_event(stop, LV_EVENT_CLICKED, NULL);
    assert(stop_count == 1 && last_action == UI_DSH_ACTION_STOP);

    /* ---- 审批弹窗（原有行为保持） ---- */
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
    assert(area.x1 + area.x2 == UI_HOR_RES - 1);
    assert(area.y2 == UI_VER_RES - 1 - 20);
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

    lv_obj_send_event(allow_btn, LV_EVENT_CLICKED, NULL);
    assert(allow_count == 1 && last_action == UI_DSH_ACTION_ALLOW);
    assert(lv_obj_has_state(allow_btn, LV_STATE_DISABLED));
    assert(lv_obj_has_state(deny_btn, LV_STATE_DISABLED));
    lv_obj_send_event(deny_btn, LV_EVENT_CLICKED, NULL);
    assert(deny_count == 0);

    ui_dsh_approval_t info2 = { .tool = "edit_file", .text = "main.c" };
    ui_dsh_monitor_show_approval(&info2);
    assert(!lv_obj_has_state(allow_btn, LV_STATE_DISABLED));
    assert(!lv_obj_has_state(deny_btn, LV_STATE_DISABLED));
    assert(lv_obj_has_flag(reason_line, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_has_flag(cwd_line, LV_OBJ_FLAG_HIDDEN));
    assert(!lv_obj_has_flag(text_line, LV_OBJ_FLAG_HIDDEN));
    lv_obj_send_event(deny_btn, LV_EVENT_CLICKED, NULL);
    assert(deny_count == 1 && last_action == UI_DSH_ACTION_DENY);

    ui_dsh_monitor_on_mode_leave();
    assert(!ui_dsh_monitor_is_approval_visible());
    assert(!lv_obj_has_state(allow_btn, LV_STATE_DISABLED));
    ui_dsh_monitor_show_approval(&info);
    assert(ui_dsh_monitor_is_approval_visible());
    ui_dsh_monitor_close_for_lock();
    assert(!ui_dsh_monitor_is_approval_visible());

    /* ---- 停止键启用/禁用与配对确认弹窗（原有行为保持） ---- */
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
