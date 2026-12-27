/* DSH 监控页面回归：真实 LVGL + 生产 ui_dsh_monitor.c / ui_common.c。
 *
 * 覆盖 v5 分页转录 UI：
 *   - 页面深色不透明背景、固定 11 行窗口、标题/总体状态/停止键；
 *   - 两页 PSRAM 缓冲、文本角色连续拼接/折行、步骤行与 detail 缩进摘要行；
 *   - 步骤增量更新（状态/耗时/detail 增删/新步骤追加）、本地 running 计时；
 *   - 用户消息右侧圆角气泡（文字气泡内左对齐）、气泡与步骤间隔一行；
 *   - 右侧停止键默认隐藏、非空闲滑入/空闲滑出动画与加高后的内容区；
 *   - 加载占位、“有新内容”徽标、边界页请求回调与跟随最新页；
 *   - 页缓存换页（插入旧页）时保持阅读锚点；
 *   - 总体状态右侧本轮计时（整秒精度、“用时：1m20s”格式）；
 *   - 审批/问答弹窗显示时播放通知栏展开震动；
 *   - 审批弹窗与配对确认弹窗原有行为。
 * 不访问网络、SD、Flash 或物理显示。 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define UI_HOST_HAPTIC_RECORD 1
#include "../../main/ui/ui_common.c"
#include "../../main/ui/ui_dsh_monitor.c"

static unsigned notify_events;
void ui_host_haptic_record(haptic_event_t event)
{
    if (event == HAPTIC_EVENT_NOTIFY) ++notify_events;
}

const lv_font_t *ui_font_18(void) { return &lv_font_montserrat_18; }
const lv_font_t *ui_font_22(void) { return &lv_font_montserrat_22; }

static unsigned stop_count, allow_count, deny_count;
static unsigned voice_start_count, voice_stop_count, voice_cancel_count;
static unsigned send_count;
static char send_text[UI_DSH_VOICE_TEXT_MAX + 1];
static ui_dsh_action_t last_action;
static unsigned q_answer_count;
static char q_answer_id[97];
static uint16_t q_answer_masks[8];
static size_t q_answer_questions;

typedef struct {
    uint8_t type;
    int32_t value;
} rec_event_t;
static rec_event_t rec[64];
static int rec_n;

static void on_view(ui_dsh_view_event_t event, int32_t value)
{
    if (rec_n < (int)(sizeof(rec) / sizeof(rec[0]))) {
        rec[rec_n].type = (uint8_t)event;
        rec[rec_n].value = value;
        rec_n++;
    }
}

static void rec_clear(void) { rec_n = 0; }

static bool rec_has(uint8_t type, int32_t value)
{
    for (int i = 0; i < rec_n; ++i) {
        if (rec[i].type == type && rec[i].value == value) return true;
    }
    return false;
}

static void on_question_answer(const char *id, const uint16_t *masks,
                               size_t count)
{
    q_answer_count++;
    if (id) snprintf(q_answer_id, sizeof(q_answer_id), "%s", id);
    q_answer_questions = count;
    for (size_t i = 0; i < count && i < 8; ++i)
        q_answer_masks[i] = masks[i];
}

static void on_action(ui_dsh_action_t action)
{
    last_action = action;
    if (action == UI_DSH_ACTION_STOP) ++stop_count;
    else if (action == UI_DSH_ACTION_ALLOW) ++allow_count;
    else if (action == UI_DSH_ACTION_DENY) ++deny_count;
    else if (action == UI_DSH_ACTION_VOICE_START) ++voice_start_count;
    else if (action == UI_DSH_ACTION_VOICE_STOP) ++voice_stop_count;
    else if (action == UI_DSH_ACTION_VOICE_CANCEL) ++voice_cancel_count;
}

static void on_send_text(const char *text)
{
    ++send_count;
    snprintf(send_text, sizeof(send_text), "%s", text ? text : "");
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

static int32_t row_x(lv_obj_t *layer, int index)
{
    lv_area_t la, ra;
    lv_obj_get_coords(layer, &la);
    lv_obj_get_coords(lv_obj_get_child(layer, index), &ra);
    return ra.x1 - la.x1;
}

static void advance_anim(void)
{
    lv_timer_handler();
    lv_tick_inc(UI_ANIM_DURATION_MS + 20);
    lv_timer_handler();
    lv_obj_update_layout(lv_screen_active());
}

static void check_duration(uint32_t ms, const char *expected)
{
    char buf[24];
    format_duration(ms, buf, sizeof(buf));
    assert(!strcmp(buf, expected));
}

static ui_dsh_page_item_t step_item(const char *id, const char *label,
                                    uint8_t state, uint32_t dur, int32_t page,
                                    const char *detail)
{
    ui_dsh_page_item_t it;
    memset(&it, 0, sizeof(it));
    it.kind = UI_DSH_PAGE_ITEM_STEP;
    it.id = id;
    it.label = label;
    it.state = state;
    it.duration_ms = dur;
    it.page = page;
    it.detail = detail;
    return it;
}

static ui_dsh_page_item_t text_item(uint8_t role, const char *text)
{
    ui_dsh_page_item_t it;
    memset(&it, 0, sizeof(it));
    it.kind = UI_DSH_PAGE_ITEM_TEXT;
    it.role = role;
    it.text = text;
    return it;
}

int main(void)
{
    lv_init();
    lv_display_t *display = lv_display_create(UI_HOR_RES, UI_VER_RES);
    static uint8_t pixels[UI_HOR_RES * 20 * 2];
    lv_display_set_buffers(display, pixels, NULL, sizeof(pixels),
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, flush);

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
    /* 与番茄钟/闹钟共用固定壁纸层 + 深色半透明遮罩，DSH 遮罩更深。 */
    assert(lv_obj_get_style_bg_opa(page, 0) == DSH_PAGE_BG_OPA);
    assert(DSH_PAGE_BG_OPA == LV_OPA_80);
    assert(lv_color_eq(lv_obj_get_style_bg_color(page, 0),
                       UI_COLOR_PAGE_BG_DARK));
    assert(lv_obj_has_flag(page, LV_OBJ_FLAG_EVENT_BUBBLE));
    assert(lv_obj_has_flag(page, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_get_child_count(page) == 12);

    lv_obj_t *title = lv_obj_get_child(page, 0);
    lv_obj_t *status_row = lv_obj_get_child(page, 1);
    lv_obj_t *status = lv_obj_get_child(status_row, 0);
    lv_obj_t *timer = lv_obj_get_child(status_row, 1);
    lv_obj_t *list = lv_obj_get_child(page, 2);
    lv_obj_t *bubble_layer = lv_obj_get_child(page, 3);
    lv_obj_t *rows_layer = lv_obj_get_child(page, 4);
    lv_obj_t *loading = lv_obj_get_child(page, 5);
    lv_obj_t *new_hint = lv_obj_get_child(page, 6);
    lv_obj_t *voice_overlay = lv_obj_get_child(page, 7);
    lv_obj_t *voice_input = lv_obj_get_child(page, 8);
    lv_obj_t *voice_back = lv_obj_get_child(page, 9);
    lv_obj_t *voice_send = lv_obj_get_child(page, 10);
    lv_obj_t *stop = lv_obj_get_child(page, 11);
    lv_obj_t *voice_textarea = lv_obj_get_child(voice_input, 0);
    lv_obj_t *voice_hint = lv_obj_get_child(voice_input, 1);
    assert(lv_obj_check_type(title, &lv_label_class));
    assert(lv_obj_check_type(status_row, &lv_obj_class));
    assert(lv_obj_get_child_count(status_row) == 2);
    assert(lv_obj_check_type(status, &lv_label_class));
    assert(lv_obj_check_type(timer, &lv_label_class));
    assert(lv_obj_check_type(list, &lv_obj_class));
    assert(lv_obj_check_type(rows_layer, &lv_obj_class));
    assert(!strcmp(lv_label_get_text(title), "未连接"));
    assert(!strcmp(lv_label_get_text(status), "等待连接"));
    assert(lv_obj_get_style_text_font(title, 0) == ui_font_18());
    assert(lv_obj_get_style_text_font(status, 0) == ui_font_18());
    assert(lv_obj_get_width(status) == 400 && lv_obj_get_height(status) == 22);
    assert(lv_obj_get_width(status_row) == 400 &&
           lv_obj_get_height(status_row) == 22);
    assert(lv_obj_get_width(timer) == DSH_STATUS_TIMER_WIDTH &&
           lv_obj_get_height(timer) == 22);
    assert(lv_obj_get_style_text_font(timer, 0) == ui_font_18());
    assert(lv_obj_get_style_text_align(timer, 0) == LV_TEXT_ALIGN_RIGHT);
    assert(lv_obj_has_flag(timer, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_get_width(list) == 400 && lv_obj_get_height(list) == 342);
    assert(lv_obj_get_child_count(list) == 1);
    assert(lv_obj_get_width(rows_layer) == 392 &&
           lv_obj_get_height(rows_layer) == 336);
    assert(lv_obj_get_child_count(bubble_layer) == DSH_BUBBLE_MAX_VISIBLE);
    for (int i = 0; i < (int)DSH_BUBBLE_MAX_VISIBLE; ++i)
        assert(lv_obj_has_flag(lv_obj_get_child(bubble_layer, i),
                               LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_get_width(bubble_layer) == 392 &&
           lv_obj_get_height(bubble_layer) == 336);
    assert(lv_obj_get_child_count(rows_layer) == DSH_VISIBLE_ROWS);
    for (int i = 0; i < (int)DSH_VISIBLE_ROWS; ++i) {
        lv_obj_t *row = lv_obj_get_child(rows_layer, i);
        assert(lv_obj_check_type(row, &lv_label_class));
        assert(lv_obj_get_width(row) == 392 && lv_obj_get_height(row) == 22);
        assert(lv_obj_get_style_text_font(row, 0) == ui_font_18());
        assert(lv_obj_has_flag(row, LV_OBJ_FLAG_HIDDEN));
    }
    assert(lv_obj_has_flag(loading, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_has_flag(new_hint, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_has_flag(voice_overlay, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_has_flag(voice_input, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_has_flag(voice_back, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_has_flag(voice_send, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_get_width(voice_input) == DSH_VOICE_INPUT_W &&
           lv_obj_get_height(voice_input) == DSH_VOICE_INPUT_H);
    assert(lv_obj_get_child_count(voice_input) == 2);
    assert(lv_obj_check_type(voice_textarea, &lv_textarea_class));
    assert(lv_obj_check_type(voice_hint, &lv_label_class));
    assert(lv_obj_get_width(voice_textarea) ==
           DSH_VOICE_INPUT_W - 2 * DSH_VOICE_INPUT_PAD);
    assert(lv_obj_get_height(voice_textarea) == DSH_VOICE_INPUT_TEXT_H);
    assert(lv_obj_get_x(voice_textarea) == DSH_VOICE_INPUT_PAD);
    assert(lv_obj_get_y(voice_textarea) == DSH_VOICE_INPUT_PAD);
    assert(!strcmp(lv_textarea_get_placeholder_text(voice_textarea),
                   "按住麦克风说话"));
    assert(!strcmp(lv_textarea_get_text(voice_textarea), ""));
    assert(!lv_textarea_get_cursor_click_pos(voice_textarea));
    /* 光标：2px 白色左竖线，500ms 闪烁；占位文字为次要灰。 */
    assert(lv_obj_get_style_border_width(voice_textarea,
                                         LV_PART_CURSOR) == 2);
    assert(lv_obj_get_style_border_side(voice_textarea,
                                        LV_PART_CURSOR) ==
           LV_BORDER_SIDE_LEFT);
    assert(lv_obj_get_style_anim_duration(voice_textarea,
                                          LV_PART_CURSOR) ==
           DSH_VOICE_CURSOR_BLINK_MS);
    assert(lv_color_eq(lv_obj_get_style_text_color(
                           voice_textarea, LV_PART_TEXTAREA_PLACEHOLDER),
                       UI_COLOR_TEXT_MUTED));
    assert(lv_obj_get_width(voice_back) == DSH_VOICE_AUX_SIZE &&
           lv_obj_get_height(voice_back) == DSH_VOICE_AUX_SIZE);
    assert(lv_obj_get_width(voice_send) == DSH_VOICE_AUX_SIZE &&
           lv_obj_get_height(voice_send) == DSH_VOICE_AUX_SIZE);
    assert(lv_obj_get_style_radius(voice_back, 0) == LV_RADIUS_CIRCLE);
    assert(lv_obj_get_style_radius(voice_send, 0) == LV_RADIUS_CIRCLE);
    assert(s_page_slots != NULL);
    assert(s_ui_page_count == 0);

    assert(lv_obj_get_width(stop) == 84 && lv_obj_get_height(stop) == 84);
    assert(lv_obj_get_style_radius(stop, 0) == LV_RADIUS_CIRCLE);
    assert(lv_obj_get_style_bg_opa(stop, 0) == LV_OPA_COVER);
    assert(lv_obj_get_style_border_width(stop, 0) == 0);
    assert(lv_obj_has_flag(stop, LV_OBJ_FLAG_CLICKABLE));
    assert(lv_obj_has_flag(stop, LV_OBJ_FLAG_USER_1));
    assert(lv_obj_get_child_count(stop) == 2);
    lv_obj_t *stop_icon = lv_obj_get_child(stop, 0);
    lv_obj_t *mic_icon = lv_obj_get_child(stop, 1);
    assert(lv_obj_get_width(stop_icon) == 28 && lv_obj_get_height(stop_icon) == 22);
    assert(lv_obj_get_style_radius(stop_icon, 0) == 6);
    assert(lv_obj_get_width(mic_icon) == DSH_MIC_ICON_W &&
           lv_obj_get_height(mic_icon) == DSH_MIC_ICON_H);
    assert(lv_obj_has_flag(mic_icon, LV_OBJ_FLAG_HIDDEN));

    lv_obj_remove_flag(page, LV_OBJ_FLAG_HIDDEN);
    lv_obj_update_layout(lv_screen_active());
    lv_area_t area, list_area, rows_area;
    assert(lv_obj_get_style_x(stop, 0) == DSH_STOP_HIDDEN_X);
    assert(lv_obj_get_style_y(stop, 0) == DSH_STOP_Y);
    assert(!s_stop_visible);

    ui_dsh_monitor_set_action_callback(on_action);
    ui_dsh_monitor_set_send_text_callback(on_send_text);
    ui_dsh_monitor_set_view_callback(on_view);
    ui_dsh_monitor_set_session_title("修复构建脚本");
    ui_dsh_monitor_set_task_status("运行命令");
    assert(!strcmp(lv_label_get_text(title), "修复构建脚本"));
    assert(!strcmp(lv_label_get_text(status), "运行命令"));
    ui_dsh_monitor_set_session_title(NULL);
    ui_dsh_monitor_set_task_status("");
    assert(!strcmp(lv_label_get_text(title), "未连接"));
    assert(!strcmp(lv_label_get_text(status), "等待连接"));

    /* ---- 状态右侧本轮计时：整秒精度、与步骤相同格式、隐藏恢复整行 ---- */
    ui_dsh_monitor_set_turn_timer(true, 80);
    assert(!lv_obj_has_flag(timer, LV_OBJ_FLAG_HIDDEN));
    assert(!strcmp(lv_label_get_text(timer), "用时：1m20s"));
    assert(lv_obj_get_width(status) == DSH_STATUS_WIDTH); /* 始终整行居中 */
    lv_obj_update_layout(lv_screen_active());
    lv_area_t timer_area, status_area, row_area;
    lv_obj_get_coords(timer, &timer_area);
    lv_obj_get_coords(status, &status_area);
    lv_obj_get_coords(status_row, &row_area);
    assert(status_area.x1 + status_area.x2 == row_area.x1 + row_area.x2);
    assert(timer_area.x1 > status_area.x1);
    assert(timer_area.x2 == row_area.x2); /* 计时标签右对齐到状态行右缘 */
    ui_dsh_monitor_set_turn_timer(true, 12);
    assert(!strcmp(lv_label_get_text(timer), "用时：12s"));
    ui_dsh_monitor_set_turn_timer(true, 3720);
    assert(!strcmp(lv_label_get_text(timer), "用时：1h02m"));
    ui_dsh_monitor_set_turn_timer(true, 0);
    assert(!strcmp(lv_label_get_text(timer), "用时：0s"));
    ui_dsh_monitor_set_turn_timer(false, 0);
    assert(lv_obj_has_flag(timer, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_get_width(status) == DSH_STATUS_WIDTH);

    /* ---- reset + 元数据：页面未到达时显示滚动区加载占位 ---- */
    lv_tick_inc(1000);
    ui_dsh_monitor_reset_turn();
    ui_dsh_monitor_set_view_info(2, 1);
    lv_obj_update_layout(lv_screen_active());
    lv_obj_get_coords(rows_layer, &rows_area);
    lv_obj_get_coords(list, &list_area);
    lv_obj_get_coords(status, &area);
    assert(area.y1 == 82); /* 有页面元数据时总体状态固定到标题下方 */
    assert(!lv_obj_has_flag(loading, LV_OBJ_FLAG_HIDDEN));
    for (int i = 0; i < (int)DSH_VISIBLE_ROWS; ++i)
        assert(!row_visible(rows_layer, i));
    rec_clear();

    /* ---- 两页内容：用户文本、步骤(含 detail)、最终回答连续拼接 ---- */
    ui_dsh_page_item_t p0_items[4] = {
        text_item(UI_DSH_TEXT_ROLE_USER, "用户消息\n\n第二段"),
        step_item("think:1", "思考", UI_DSH_STEP_DONE, 2400, 0, NULL),
        step_item("tool:1", "运行命令", UI_DSH_STEP_RUNNING, 1200, 0,
                  "Get exact slot registration examples for global panel"),
        step_item("tool:2", "修改文件", UI_DSH_STEP_FAILED, 800, 0,
                  "运行失败摘要"),
    };
    ui_dsh_page_item_t p1_items[2] = {
        text_item(UI_DSH_TEXT_ROLE_ANSWER, "第一段"),
        text_item(UI_DSH_TEXT_ROLE_ANSWER, "第二段\n第三行"),
    };
    ui_dsh_page_view_t views[2] = {
        {.page_index = 0, .revision = 1, .items = p0_items, .item_count = 4},
        {.page_index = 1, .revision = 1, .items = p1_items, .item_count = 2},
    };
    ui_dsh_monitor_set_task_status("运行命令");
    ui_dsh_monitor_set_pages(views, 2);
    lv_obj_update_layout(lv_screen_active());
    assert(lv_obj_has_flag(loading, LV_OBJ_FLAG_HIDDEN));
    assert(s_ui_page_count == 2);
    assert(s_ui_pages[0]->page_index == 0 &&
           s_ui_pages[1]->page_index == 1);
    assert(!s_ui_pages[0]->has_answer && s_ui_pages[1]->has_answer);
    assert(s_ui_pages[0]->line_count == 9); /* 3 气泡行 + 1 空行 + 5 步骤行 */
    assert(s_ui_pages[1]->line_count == 2);
    assert(s_ui_pages[0]->bubble_count == 1);
    const ui_bubble_t *bub = &s_ui_pages[0]->bubbles[0];
    assert(bub->start_line == 0 && bub->line_count == 3);
    assert(bub->width >= DSH_USER_BUBBLE_MIN_W &&
           bub->width <= DSH_USER_BUBBLE_MAX_W);
    assert(bub->width > 2 * DSH_BUBBLE_PAD_X);

    assert(row_visible(rows_layer, 0) && row_visible(rows_layer, 10));
    assert(!row_visible(rows_layer, 11));
    assert(!strcmp(row_text(rows_layer, 0), "用户消息"));
    assert(row_visible(rows_layer, 1) && !strcmp(row_text(rows_layer, 1), ""));
    assert(!strcmp(row_text(rows_layer, 2), "第二段"));
    /* 用户气泡内文字保持左对齐，标签整体缩进到右侧气泡内部。 */
    for (int i = 0; i < 3; ++i) {
        lv_obj_t *r = lv_obj_get_child(rows_layer, i);
        assert(lv_obj_get_style_text_align(r, 0) == LV_TEXT_ALIGN_LEFT);
        assert(row_x(rows_layer, i) ==
               (392 - (int32_t)bub->width) + DSH_BUBBLE_PAD_X);
        assert(lv_obj_get_width(r) ==
               (int32_t)bub->width - 2 * DSH_BUBBLE_PAD_X);
    }
    /* 气泡背景：右侧圆角矩形，覆盖 3 行用户文本，不包含下方间隔行。 */
    lv_area_t layer_area, bg_area;
    lv_obj_get_coords(bubble_layer, &layer_area);
    lv_obj_t *bg0 = lv_obj_get_child(bubble_layer, 0);
    assert(!lv_obj_has_flag(bg0, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_get_style_bg_opa(bg0, 0) == LV_OPA_COVER);
    assert(lv_color_eq(lv_obj_get_style_bg_color(bg0, 0),
                       UI_COLOR_CONTROL_BG));
    assert(lv_obj_get_style_radius(bg0, 0) == DSH_BUBBLE_RADIUS);
    lv_obj_update_layout(lv_screen_active());
    lv_obj_get_coords(bg0, &bg_area);
    assert(bg_area.x1 - layer_area.x1 == 392 - (int32_t)bub->width);
    assert(bg_area.x2 - bg_area.x1 + 1 == (int32_t)bub->width);
    assert(bg_area.y1 == layer_area.y1);
    assert(bg_area.y2 - bg_area.y1 + 1 == 3 * DSH_ROW_PITCH);
    assert(lv_obj_has_flag(lv_obj_get_child(bubble_layer, 1),
                           LV_OBJ_FLAG_HIDDEN));

    /* 用户消息与步骤之间自动空一整行（非气泡）。 */
    assert(row_visible(rows_layer, 3) && !strcmp(row_text(rows_layer, 3), ""));
    assert(row_x(rows_layer, 3) == 0 &&
           lv_obj_get_width(lv_obj_get_child(rows_layer, 3)) == 392);
    ui_line_view_t spacer_view;
    assert(get_line_view(3, &spacer_view));
    assert(!spacer_view.has_bubble && !strcmp(spacer_view.text, ""));

    assert(!strcmp(row_text(rows_layer, 4), "已完成 思考 2.4s"));
    assert(!strcmp(row_text(rows_layer, 5), "运行中 运行命令 1.2s："));
    assert(lv_color_eq(lv_obj_get_style_text_color(
                           lv_obj_get_child(rows_layer, 5), 0),
                       UI_COLOR_TEXT));
    assert(!strcmp(row_text(rows_layer, 6),
                   "Get exact slot registration examples for global panel"));
    assert(row_x(rows_layer, 6) == 12);
    assert(lv_obj_get_width(lv_obj_get_child(rows_layer, 6)) == 380);
    assert(lv_color_eq(lv_obj_get_style_text_color(
                           lv_obj_get_child(rows_layer, 6), 0),
                       UI_COLOR_TEXT_MUTED));
    assert(!strcmp(row_text(rows_layer, 7), "失败 修改文件 0.8s："));
    assert(lv_color_eq(lv_obj_get_style_text_color(
                           lv_obj_get_child(rows_layer, 7), 0),
                       UI_COLOR_TEXT_SECONDARY));
    assert(!strcmp(row_text(rows_layer, 8), "运行失败摘要"));
    assert(row_x(rows_layer, 8) == 12);
    assert(!strcmp(row_text(rows_layer, 9), "第一段第二段")); /* 同角色连续拼接 */
    assert(!strcmp(row_text(rows_layer, 10), "第三行"));
    assert(lv_obj_get_style_text_align(lv_obj_get_child(rows_layer, 9), 0) ==
           LV_TEXT_ALIGN_LEFT);

    /* 本地 running 计时只刷新可见首行，摘要行保持不变。 */
    lv_tick_inc(300);
    refresh_visible_rows();
    assert(!strcmp(row_text(rows_layer, 5), "运行中 运行命令 1.5s："));
    assert(!strcmp(row_text(rows_layer, 6),
                   "Get exact slot registration examples for global panel"));

    /* ---- 增量 upsert_step：状态/耗时/detail 增删/新步骤追加 ---- */
    ui_dsh_step_view_t sv = {
        .id = "tool:1", .label = "运行命令",
        .detail = "Get exact slot registration examples for global panel",
        .state = UI_DSH_STEP_DONE, .duration_ms = 2000, .page = 0,
    };
    ui_dsh_monitor_upsert_step(&sv);
    lv_obj_update_layout(lv_screen_active());
    assert(!strcmp(row_text(rows_layer, 5), "已完成 运行命令 2s："));
    assert(lv_color_eq(lv_obj_get_style_text_color(
                           lv_obj_get_child(rows_layer, 5), 0),
                       UI_COLOR_TEXT_SECONDARY));
    assert(!strcmp(row_text(rows_layer, 6),
                   "Get exact slot registration examples for global panel"));

    ui_dsh_step_view_t sv2 = {
        .id = "tool:2", .label = "修改文件", .detail = NULL,
        .state = UI_DSH_STEP_FAILED, .duration_ms = 800, .page = 0,
    };
    ui_dsh_monitor_upsert_step(&sv2);
    lv_obj_update_layout(lv_screen_active());
    assert(s_ui_pages[0]->line_count == 8);
    assert(!strcmp(row_text(rows_layer, 7), "失败 修改文件 0.8s")); /* 无冒号 */
    assert(!strcmp(row_text(rows_layer, 8), "第一段第二段"));
    assert(!strcmp(row_text(rows_layer, 9), "第三行"));
    sv2.detail = "恢复摘要";
    ui_dsh_monitor_upsert_step(&sv2);
    lv_obj_update_layout(lv_screen_active());
    assert(s_ui_pages[0]->line_count == 9);
    assert(!strcmp(row_text(rows_layer, 7), "失败 修改文件 0.8s："));
    assert(!strcmp(row_text(rows_layer, 8), "恢复摘要"));
    assert(!strcmp(row_text(rows_layer, 9), "第一段第二段"));

    /* 编辑/写入 diff 行数：成功步骤末尾显示带冒号，+N 绿色、-N 红色。 */
    sv2.detail = NULL;
    sv2.state = UI_DSH_STEP_DONE;
    sv2.has_diff = true;
    sv2.diff_added = 2;
    sv2.diff_removed = 3;
    ui_dsh_monitor_upsert_step(&sv2);
    lv_obj_update_layout(lv_screen_active());
    assert(s_ui_pages[0]->line_count == 8); /* detail 行移除，仍保留 diff */
    assert(!strcmp(row_text(rows_layer, 7),
                   "已完成 修改文件 0.8s：#3fb950 +2# #f85149 -3#"));
    assert(lv_label_get_recolor(lv_obj_get_child(rows_layer, 7)));
    assert(!lv_label_get_recolor(lv_obj_get_child(rows_layer, 4)));
    assert(lv_color_eq(lv_obj_get_style_text_color(
                           lv_obj_get_child(rows_layer, 7), 0),
                       UI_COLOR_TEXT_SECONDARY));
    assert(!strcmp(row_text(rows_layer, 8), "第一段第二段"));
    assert(!strcmp(row_text(rows_layer, 9), "第三行"));

    ui_dsh_step_view_t sv3 = {
        .id = "think:new", .label = "思考", .detail = NULL,
        .state = UI_DSH_STEP_RUNNING, .duration_ms = 0, .page = 0,
    };
    ui_dsh_monitor_upsert_step(&sv3);
    lv_obj_update_layout(lv_screen_active());
    assert(s_ui_pages[0]->step_count == 4);
    assert(s_ui_pages[0]->line_count == 9);
    ui_line_view_t lv;
    assert(get_line_view(8, &lv));
    assert(lv.text && !strcmp(lv.text, "运行中 思考 0.0s"));
    assert(lv.x == 0 && lv.width == 392 && !lv.has_bubble && !lv.recolor);

    /* 未缓存页面的 upsert_step 被忽略。 */
    ui_dsh_step_view_t sv_missing = {
        .id = "x", .label = "思考", .state = UI_DSH_STEP_DONE,
        .duration_ms = 10, .page = 5,
    };
    ui_dsh_monitor_upsert_step(&sv_missing);
    assert(s_ui_page_count == 2 && s_ui_pages[0]->step_count == 4);

    /* “有新内容”提示：仅在滚动区有内容时显示。 */
    ui_dsh_monitor_set_new_content_hint(true);
    lv_obj_update_layout(lv_screen_active());
    assert(!lv_obj_has_flag(new_hint, LV_OBJ_FLAG_HIDDEN));
    ui_dsh_monitor_set_new_content_hint(false);
    lv_obj_update_layout(lv_screen_active());
    assert(lv_obj_has_flag(new_hint, LV_OBJ_FLAG_HIDDEN));

    /* ---- 页面先只有用户气泡、步骤稍后 upsert 追加：自动补间隔行 ---- */
    ui_dsh_page_item_t user_only_items[1] = {
        text_item(UI_DSH_TEXT_ROLE_USER, "只有用户消息"),
    };
    ui_dsh_page_view_t user_only_view = {
        .page_index = 0, .revision = 40,
        .items = user_only_items, .item_count = 1,
    };
    ui_dsh_monitor_reset_turn();
    ui_dsh_monitor_set_view_info(1, 0);
    ui_dsh_monitor_set_pages(&user_only_view, 1);
    lv_obj_update_layout(lv_screen_active());
    assert(s_ui_pages[0]->line_count == 1);
    assert(s_ui_pages[0]->bubble_count == 1 &&
           s_ui_pages[0]->bubbles[0].line_count == 1);
    ui_dsh_step_view_t append_step = {
        .id = "append:1", .label = "思考", .detail = NULL,
        .state = UI_DSH_STEP_RUNNING, .duration_ms = 0, .page = 0,
    };
    ui_dsh_monitor_upsert_step(&append_step);
    lv_obj_update_layout(lv_screen_active());
    assert(s_ui_pages[0]->line_count == 3); /* 气泡 + 间隔空行 + 步骤 */
    ui_line_view_t gap_view, step_view;
    assert(get_line_view(1, &gap_view));
    assert(!gap_view.has_bubble && !strcmp(gap_view.text, ""));
    assert(get_line_view(2, &step_view));
    assert(!step_view.has_bubble &&
           !strcmp(step_view.text, "运行中 思考 0.0s"));

    /* ---- 长步骤页滚动/邻居请求/锚点保持/跟随最新 ---- */
    static ui_dsh_page_item_t scroll_items[3][25];
    static char scroll_ids[3][25][16];
    for (int p = 0; p < 3; ++p) {
        for (int i = 0; i < 25; ++i) {
            snprintf(scroll_ids[p][i], sizeof(scroll_ids[p][i]), "p%d-i%d", p, i);
            scroll_items[p][i] = step_item(
                scroll_ids[p][i], "运行命令", UI_DSH_STEP_DONE,
                1000 + (uint32_t)i, p + 1, NULL);
        }
    }
    ui_dsh_monitor_reset_turn();
    ui_dsh_monitor_set_view_info(4, 3);
    rec_clear();
    ui_dsh_page_view_t cache_a[2] = {
        {.page_index = 2, .revision = 10, .items = scroll_items[1], .item_count = 25},
        {.page_index = 3, .revision = 11, .items = scroll_items[2], .item_count = 25},
    };
    ui_dsh_monitor_set_task_status("运行命令");
    ui_dsh_monitor_set_pages(cache_a, 2);
    lv_obj_update_layout(lv_screen_active());
    assert(s_ui_page_count == 2);
    assert(lv_obj_get_scroll_bottom(list) <= 2); /* 跟随最新步骤页底部 */
    assert(lv_obj_get_scroll_y(list) > 0);

    /* 用户上翻到第 2 页中间：离开底部，不请求边界页，通知后端 follow=false。 */
    rec_clear();
    lv_obj_scroll_to_y(list, 2 * DSH_ROW_PITCH, LV_ANIM_OFF);
    lv_obj_update_layout(list);
    evaluate_user_scroll();
    assert(rec_has(UI_DSH_VIEW_EVENT_FOLLOWING_LATEST, 0));
    assert(!s_following_latest);

    /* 新缓存 [page1(5行), page2(15行)]：page2 未变复用，插入 page1 后保持
     * 原阅读锚点（page2 第 2 行仍在视口顶部附近）-> 滚动位置增加 5 行。 */
    static ui_dsh_page_item_t page1_items[5];
    static char page1_ids[5][16];
    for (int i = 0; i < 5; ++i) {
        snprintf(page1_ids[i], sizeof(page1_ids[i]), "p1-i%d", i);
        page1_items[i] = step_item(page1_ids[i], "读取文件",
                                   UI_DSH_STEP_DONE, 500, 1, NULL);
    }
    ui_dsh_page_view_t cache_b[2] = {
        {.page_index = 1, .revision = 12, .items = page1_items, .item_count = 5},
        {.page_index = 2, .revision = 10, .items = scroll_items[1], .item_count = 25},
    };
    ui_dsh_monitor_set_pages(cache_b, 2);
    lv_obj_update_layout(lv_screen_active());
    assert(s_ui_page_count == 2);
    assert(s_ui_pages[0]->page_index == 1 &&
           s_ui_pages[1]->page_index == 2);
    assert(lv_obj_get_scroll_y(list) == (5 + 2) * DSH_ROW_PITCH);

    /* 滚到已加载内容顶部 -> 请求 page0；滚到底部 -> 请求 page3。 */
    rec_clear();
    lv_obj_scroll_to_y(list, 0, LV_ANIM_OFF);
    lv_obj_update_layout(list);
    evaluate_user_scroll();
    assert(rec_has(UI_DSH_VIEW_EVENT_REQUEST_PAGE, 0));
    rec_clear();
    lv_obj_scroll_to_y(list, LV_COORD_MAX, LV_ANIM_OFF);
    lv_obj_update_layout(list);
    evaluate_user_scroll();
    assert(rec_has(UI_DSH_VIEW_EVENT_REQUEST_PAGE, 3));

    /* 滚到最新页（page3）底部 -> following_latest 重新为 true。 */
    ui_dsh_page_view_t cache_c[2] = {
        {.page_index = 2, .revision = 10, .items = scroll_items[1], .item_count = 25},
        {.page_index = 3, .revision = 11, .items = scroll_items[2], .item_count = 25},
    };
    ui_dsh_monitor_set_pages(cache_c, 2);
    lv_obj_update_layout(lv_screen_active());
    s_following_latest = false;
    rec_clear();
    lv_obj_scroll_to_y(list, LV_COORD_MAX, LV_ANIM_OFF);
    lv_obj_update_layout(list);
    evaluate_user_scroll();
    assert(rec_has(UI_DSH_VIEW_EVENT_FOLLOWING_LATEST, 1));
    assert(s_following_latest);

    /* ---- 最终回答页：跟随最新页时停在回答页开头 ---- */
    static ui_dsh_page_item_t answer_steps[20];
    static char answer_step_ids[20][16];
    for (int i = 0; i < 20; ++i) {
        snprintf(answer_step_ids[i], sizeof(answer_step_ids[i]), "as-%d", i);
        answer_steps[i] = step_item(answer_step_ids[i], "思考",
                                    UI_DSH_STEP_DONE, 1000, 0, NULL);
    }
    static char answer_text[256];
    int apos = 0;
    for (int i = 0; i < 16; ++i) {
        int n = snprintf(answer_text + apos, sizeof(answer_text) - apos,
                         "回答第%d行\n", i);
        apos += n;
    }
    if (apos > 0) answer_text[apos - 1] = '\0';
    ui_dsh_page_item_t answer_item =
        text_item(UI_DSH_TEXT_ROLE_ANSWER, answer_text);
    ui_dsh_page_view_t answer_views[2] = {
        {.page_index = 0, .revision = 20, .items = answer_steps, .item_count = 20},
        {.page_index = 1, .revision = 21, .items = &answer_item, .item_count = 1},
    };
    ui_dsh_monitor_reset_turn();
    ui_dsh_monitor_set_view_info(2, 1);
    ui_dsh_monitor_set_pages(answer_views, 2);
    lv_obj_update_layout(lv_screen_active());
    assert(s_following_latest);
    assert(s_ui_pages[1]->has_answer && s_ui_pages[1]->line_count == 16);
    assert(lv_obj_get_scroll_y(list) ==
           (int32_t)(20 * DSH_ROW_PITCH)); /* 回答页开头对齐视口顶部 */
    assert(!strcmp(row_text(rows_layer, 0), "回答第0行"));

    /* ---- 最大页压力：128 步骤 + 8192 字节纯换行文本，控件数量固定 ---- */
    static ui_dsh_page_item_t big_steps[128];
    static char big_ids[128][16];
    for (int i = 0; i < 128; ++i) {
        snprintf(big_ids[i], sizeof(big_ids[i]), "big-%d", i);
        big_steps[i] = step_item(big_ids[i], "运行命令",
                                 UI_DSH_STEP_DONE, 1000, 0, "detail");
    }
    static char nl_text[1025];
    memset(nl_text, '\n', 1024);
    nl_text[1024] = '\0';
    ui_dsh_page_item_t nl_items[8];
    for (int i = 0; i < 8; ++i)
        nl_items[i] = text_item(UI_DSH_TEXT_ROLE_ANSWER, nl_text);
    ui_dsh_page_view_t big_views[2] = {
        {.page_index = 0, .revision = 30, .items = big_steps, .item_count = 128},
        {.page_index = 1, .revision = 31, .items = nl_items, .item_count = 8},
    };
    for (int round = 0; round < 3; ++round) {
        ui_dsh_monitor_reset_turn();
        ui_dsh_monitor_set_view_info(2, 1);
        big_views[0].revision = 30 + (uint32_t)round;
        big_views[1].revision = 31 + (uint32_t)round;
        ui_dsh_monitor_set_pages(big_views, 2);
        lv_obj_update_layout(lv_screen_active());
        assert(s_ui_page_count == 2);
        assert(s_ui_pages[0]->line_count == 256); /* 128×2 行（detail 摘要） */
        assert(s_ui_pages[1]->line_count == 8192);
        assert(lv_obj_get_child_count(rows_layer) == DSH_VISIBLE_ROWS);
        assert(lv_obj_get_child_count(page) == 12);
        refresh_visible_rows();
        lv_obj_scroll_to_y(list, LV_COORD_MAX, LV_ANIM_OFF);
        lv_obj_update_layout(list);
        refresh_visible_rows();
        assert(lv_obj_get_scroll_bottom(list) <= 2);
    }
    ui_dsh_monitor_reset_turn();
    ui_dsh_monitor_set_view_info(0, -1);
    ui_dsh_monitor_set_task_status("");
    lv_obj_update_layout(lv_screen_active());
    assert(lv_obj_has_flag(loading, LV_OBJ_FLAG_HIDDEN));
    lv_obj_get_coords(status, &area);
    assert(area.y1 == 198);
    lv_obj_get_coords(list, &list_area);
    assert(list_area.y1 == 104 && list_area.y2 == 445);
    assert(list_area.y2 < UI_VER_RES);

    /* ---- 停止键：右侧中部、默认隐藏、非空闲滑入/空闲滑出（渐慢曲线） ---- */
    lv_obj_update_layout(lv_screen_active());
    assert(!s_stop_visible);
    assert(lv_obj_get_x(stop) == DSH_STOP_HIDDEN_X);
    assert(lv_obj_get_y(stop) == DSH_STOP_Y);
    ui_dsh_monitor_set_stop_visible(true);
    assert(s_stop_visible);
    assert(lv_anim_count_running() > 0);
    advance_anim();
    assert(lv_obj_get_x(stop) == DSH_STOP_SHOWN_X);
    assert(lv_obj_get_y(stop) == DSH_STOP_Y);
    ui_dsh_monitor_set_stop_visible(false);
    assert(!s_stop_visible);
    assert(lv_anim_count_running() > 0);
    advance_anim();
    assert(lv_obj_get_x(stop) == DSH_STOP_HIDDEN_X);
    ui_dsh_monitor_set_stop_visible(true);
    advance_anim();
    assert(lv_obj_get_x(stop) == DSH_STOP_SHOWN_X);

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
    unsigned notify_before = notify_events;
    ui_dsh_monitor_show_approval(&info);
    assert(notify_events == notify_before + 1);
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
    notify_before = notify_events;
    ui_dsh_monitor_show_approval(&info2);
    assert(notify_events == notify_before + 1);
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
    notify_before = notify_events;
    ui_dsh_monitor_show_approval(&info);
    assert(notify_events == notify_before + 1);
    assert(ui_dsh_monitor_is_approval_visible());
    notify_before = notify_events;
    ui_dsh_monitor_close_for_lock();
    assert(notify_events == notify_before); /* 隐藏不播放提示震动 */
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

    /* ---- 设备选项问答弹窗：更高可滚动卡片、单选/多选、跳过与回传 ---- */
    ui_dsh_monitor_set_question_answer_callback(on_question_answer);
    ui_dsh_option_t qopts0[3] = {
        { .label = "继续", .description = "按当前计划继续执行" },
        { .label = "停止", .description = "结束当前轮次" },
        { .label = "稍后", .description = NULL },
    };
    ui_dsh_option_t qopts1[2] = {
        { .label = "选项A", .description = NULL },
        { .label = "选项B", .description = "第二项说明" },
    };
    ui_dsh_question_t qs[2] = {
        {
            .header = "请选择",
            .question = "这次需要采用哪种方式继续？",
            .detail = "这是一段可选的补充说明",
            .multi_select = false,
            .options = qopts0,
            .option_count = 3,
        },
        {
            .header = NULL,
            .question = "请选择多个项目",
            .detail = NULL,
            .multi_select = true,
            .options = qopts1,
            .option_count = 2,
        },
    };
    assert(!ui_dsh_monitor_is_question_visible());
    notify_before = notify_events;
    ui_dsh_monitor_show_question("uq_test_1", qs, 2);
    assert(notify_events == notify_before + 1);
    lv_obj_update_layout(lv_layer_top());
    lv_obj_update_layout(lv_screen_active());
    assert(ui_dsh_monitor_is_question_visible());
    assert(s_q_overlay && s_q_card && s_q_scroll && s_q_submit);
    assert(lv_obj_get_width(s_q_overlay) == UI_HOR_RES);
    assert(lv_obj_get_height(s_q_overlay) == UI_VER_RES);
    assert(lv_obj_get_style_bg_opa(s_q_overlay, 0) == LV_OPA_60);
    assert(lv_obj_has_flag(s_q_overlay, LV_OBJ_FLAG_CLICKABLE));
    assert(!lv_obj_has_flag(s_q_overlay, LV_OBJ_FLAG_SCROLLABLE));
    assert(!lv_obj_has_flag(s_q_overlay, LV_OBJ_FLAG_EVENT_BUBBLE));
    assert(!lv_obj_has_flag(s_q_overlay, LV_OBJ_FLAG_GESTURE_BUBBLE));
    assert(lv_obj_get_width(s_q_card) == DSH_Q_CARD_W &&
           lv_obj_get_height(s_q_card) == DSH_Q_CARD_H);
    assert(lv_obj_get_style_radius(s_q_card, 0) == 18);
    assert(lv_obj_get_style_border_width(s_q_card, 0) == 1);
    assert(lv_color_eq(lv_obj_get_style_bg_color(s_q_card, 0),
                       lv_color_hex(0x242424)));
    lv_obj_get_coords(s_q_card, &area);
    assert(area.x1 + area.x2 == UI_HOR_RES - 1);
    assert(area.y2 == UI_VER_RES - 1 - DSH_Q_CARD_BOTTOM);
    assert(lv_obj_get_width(s_q_scroll) == DSH_Q_CONTENT_W &&
           lv_obj_get_height(s_q_scroll) == DSH_Q_SCROLL_H);
    assert(lv_obj_get_scroll_dir(s_q_scroll) == LV_DIR_VER);
    assert(lv_obj_get_child_count(s_q_scroll) == 2);
    lv_obj_update_layout(s_q_scroll);
    assert(lv_obj_get_scroll_bottom(s_q_scroll) > 0); /* 内容多时可滚动 */
    assert(lv_obj_get_width(s_q_submit) == DSH_Q_CONTENT_W &&
           lv_obj_get_height(s_q_submit) == DSH_Q_BTN_H);

    /* 选项按钮默认深灰底白字；点击单选项切换选中，再点取消即跳过。 */
    lv_obj_t *opt00 = s_q_opt_rows[0][0];
    lv_obj_t *opt01 = s_q_opt_rows[0][1];
    lv_obj_t *opt02 = s_q_opt_rows[0][2];
    lv_obj_t *mopt0 = s_q_opt_rows[1][0];
    lv_obj_t *mopt1 = s_q_opt_rows[1][1];
    assert(opt00 && opt01 && opt02 && mopt0 && mopt1);
    assert(lv_obj_has_flag(opt00, LV_OBJ_FLAG_CLICKABLE));
    assert(lv_obj_get_style_radius(opt00, 0) == 10);
    assert(lv_color_eq(lv_obj_get_style_bg_color(opt00, 0),
                       UI_COLOR_CONTROL_BG));
    assert(strcmp(lv_label_get_text(lv_obj_get_child(opt01, 0)), "停止") == 0);
    assert(strcmp(lv_label_get_text(lv_obj_get_child(opt01, 1)),
                  "结束当前轮次") == 0);

    lv_obj_send_event(opt00, LV_EVENT_CLICKED, NULL);
    assert(s_q_masks[0] == 0x0001);
    assert(lv_color_eq(lv_obj_get_style_bg_color(opt00, 0), lv_color_white()));
    assert(lv_color_eq(lv_obj_get_style_text_color(
                           lv_obj_get_child(opt00, 0), 0),
                       UI_COLOR_ON_ACCENT));
    assert(lv_color_eq(lv_obj_get_style_bg_color(opt01, 0),
                       UI_COLOR_CONTROL_BG));
    lv_obj_send_event(opt01, LV_EVENT_CLICKED, NULL); /* 单选切换 */
    assert(s_q_masks[0] == 0x0002);
    assert(lv_color_eq(lv_obj_get_style_bg_color(opt01, 0), lv_color_white()));
    assert(lv_color_eq(lv_obj_get_style_bg_color(opt00, 0),
                       UI_COLOR_CONTROL_BG));
    lv_obj_send_event(opt01, LV_EVENT_CLICKED, NULL); /* 再点取消＝跳过 */
    assert(s_q_masks[0] == 0);
    lv_obj_send_event(opt01, LV_EVENT_CLICKED, NULL);
    assert(s_q_masks[0] == 0x0002);

    /* 多选题可多选；未选择的问题提交空数组。 */
    lv_obj_send_event(mopt0, LV_EVENT_CLICKED, NULL);
    lv_obj_send_event(mopt1, LV_EVENT_CLICKED, NULL);
    assert(s_q_masks[1] == 0x0003);
    lv_obj_send_event(mopt0, LV_EVENT_CLICKED, NULL);
    assert(s_q_masks[1] == 0x0002);
    lv_obj_send_event(mopt0, LV_EVENT_CLICKED, NULL);
    assert(s_q_masks[1] == 0x0003);

    q_answer_count = 0;
    lv_obj_send_event(s_q_submit, LV_EVENT_CLICKED, NULL);
    assert(q_answer_count == 1);
    assert(!strcmp(q_answer_id, "uq_test_1"));
    assert(q_answer_questions == 2);
    assert(q_answer_masks[0] == 0x0002 && q_answer_masks[1] == 0x0003);
    assert(lv_obj_has_state(s_q_submit, LV_STATE_DISABLED));
    lv_obj_send_event(s_q_submit, LV_EVENT_CLICKED, NULL);
    assert(q_answer_count == 1); /* 提交中不重复回调 */
    lv_obj_send_event(opt00, LV_EVENT_CLICKED, NULL);
    assert(s_q_masks[0] == 0x0002); /* 提交中选项也不可改 */

    /* invalid_question_answer 后由后端解除忙碌，保留选择可修正重试。 */
    notify_before = notify_events;
    ui_dsh_monitor_question_set_busy(false);
    assert(notify_events == notify_before); /* 重试不重复播放提示震动 */
    assert(!lv_obj_has_state(s_q_submit, LV_STATE_DISABLED));
    lv_obj_send_event(opt00, LV_EVENT_CLICKED, NULL);
    assert(s_q_masks[0] == 0x0001);
    lv_obj_send_event(s_q_submit, LV_EVENT_CLICKED, NULL);
    assert(q_answer_count == 2 && q_answer_masks[0] == 0x0001);

    /* 关闭/锁屏/离开模式会隐藏问答弹窗。 */
    ui_dsh_monitor_close_for_lock();
    assert(!ui_dsh_monitor_is_question_visible());
    notify_before = notify_events;
    ui_dsh_monitor_show_question("uq_test_2", qs, 1);
    assert(notify_events == notify_before + 1);
    assert(ui_dsh_monitor_is_question_visible());
    ui_dsh_monitor_on_mode_leave();
    assert(!ui_dsh_monitor_is_question_visible());
    ui_dsh_monitor_show_question("uq_test_3", qs, 1);
    ui_dsh_monitor_hide_question();
    assert(!ui_dsh_monitor_is_question_visible());
    assert(!lv_obj_has_state(s_q_submit, LV_STATE_DISABLED));

    /* ---- 语音输入：未插入麦克风时 idle 不显示话筒键 ---- */
    ui_dsh_monitor_set_controls(false, false);
    advance_anim();
    assert(lv_obj_get_x(stop) == DSH_STOP_HIDDEN_X);
    ui_dsh_monitor_set_controls(false, true); /* 未插入麦克风，忽略 */
    advance_anim();
    assert(lv_obj_get_x(stop) == DSH_STOP_HIDDEN_X);
    assert(s_btn_kind == BTN_KIND_HIDDEN);
    ui_dsh_monitor_set_controls(false, false);
    advance_anim();

    /* ---- 插入麦克风：空闲显示话筒；点击滑到底部并展开输入框/副键 ---- */
    ui_dsh_monitor_set_microphone_present(true);
    ui_dsh_monitor_set_controls(false, true);
    assert(s_btn_phase == BTN_PHASE_SLIDE);
    advance_anim();
    assert(s_btn_pose == BTN_POSE_SHOWN && s_btn_kind == BTN_KIND_MIC);
    assert(lv_obj_get_x(stop) == DSH_STOP_SHOWN_X);
    assert(lv_obj_get_y(stop) == DSH_STOP_Y);
    assert(!lv_obj_has_flag(mic_icon, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_has_flag(stop_icon, LV_OBJ_FLAG_HIDDEN));
    assert(!lv_obj_has_state(stop, LV_STATE_DISABLED));

    lv_obj_send_event(stop, LV_EVENT_CLICKED, NULL);
    assert(s_voice_mode);
    assert(!lv_obj_has_flag(voice_overlay, LV_OBJ_FLAG_HIDDEN));
    assert(!lv_obj_has_flag(voice_input, LV_OBJ_FLAG_HIDDEN));
    assert(!lv_obj_has_flag(voice_back, LV_OBJ_FLAG_HIDDEN));
    assert(!lv_obj_has_flag(voice_send, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_has_state(voice_send, LV_STATE_DISABLED));
    assert(lv_obj_has_state(voice_back, LV_STATE_DISABLED));
    assert(!strcmp(lv_textarea_get_text(voice_textarea), ""));
    assert(!strcmp(lv_textarea_get_placeholder_text(voice_textarea),
                   "按住麦克风说话"));
    assert(lv_textarea_get_cursor_pos(voice_textarea) == 0);
    advance_anim();
    assert(s_btn_phase == BTN_PHASE_IDLE && s_btn_pose == BTN_POSE_VOICE);
    assert(lv_obj_get_x(stop) == DSH_VOICE_BTN_X);
    assert(lv_obj_get_y(stop) == DSH_VOICE_BTN_Y);
    assert(lv_obj_get_height(voice_input) == DSH_VOICE_INPUT_H);
    assert(lv_obj_get_width(voice_input) == DSH_VOICE_INPUT_W);
    assert(lv_obj_get_y(voice_input) == (UI_VER_RES - DSH_VOICE_INPUT_H) / 2);
    assert(lv_obj_get_x(voice_back) == DSH_VOICE_BACK_X);
    assert(lv_obj_get_y(voice_back) == DSH_VOICE_AUX_Y);
    assert(lv_obj_get_x(voice_send) == DSH_VOICE_SEND_X);
    assert(lv_obj_get_y(voice_send) == DSH_VOICE_AUX_Y);

    /* 按住开始录音、松开结束；提示/忙碌状态随时间更新。 */
    unsigned before_vstart = voice_start_count, before_vstop = voice_stop_count;
    lv_obj_send_event(stop, LV_EVENT_PRESSED, NULL);
    assert(voice_start_count == before_vstart + 1 && s_voice_recording);
    assert(!lv_obj_has_flag(s_voice_hint_label, LV_OBJ_FLAG_HIDDEN));
    assert(!strcmp(lv_label_get_text(s_voice_hint_label), "正在聆听..."));
    lv_obj_send_event(stop, LV_EVENT_RELEASED, NULL);
    assert(voice_stop_count == before_vstop + 1 && !s_voice_recording);
    assert(!strcmp(lv_label_get_text(s_voice_hint_label), "正在识别..."));
    ui_dsh_monitor_set_voice_busy(true);
    assert(lv_obj_has_state(voice_back, LV_STATE_DISABLED));
    assert(lv_obj_has_state(voice_send, LV_STATE_DISABLED));
    ui_dsh_monitor_set_voice_busy(false);
    ui_dsh_monitor_set_voice_status("识别失败，请重试", true);
    assert(!lv_obj_has_flag(s_voice_hint_label, LV_OBJ_FLAG_HIDDEN));
    assert(!strcmp(lv_label_get_text(s_voice_hint_label), "识别失败，请重试"));

    /* 连续两次识别自动追加，不覆盖上一段；光标始终在末尾。 */
    ui_dsh_monitor_set_voice_status(NULL, false);
    ui_dsh_monitor_append_voice_text("你好abc");
    assert(!strcmp(lv_textarea_get_text(voice_textarea), "你好abc"));
    assert(lv_textarea_get_cursor_pos(voice_textarea) == 5);
    assert(!lv_obj_has_state(voice_send, LV_STATE_DISABLED));
    assert(!lv_obj_has_state(voice_back, LV_STATE_DISABLED));
    ui_dsh_monitor_append_voice_text("，世界");
    assert(!strcmp(lv_textarea_get_text(voice_textarea), "你好abc，世界"));
    assert(lv_textarea_get_cursor_pos(voice_textarea) == 8);
    ui_dsh_monitor_append_voice_text("");
    assert(!strcmp(lv_textarea_get_text(voice_textarea), "你好abc，世界"));

    /* 退格按 UTF-8 字符逐个删除，并保持光标在剩余文字末尾。 */
    lv_obj_send_event(voice_back, LV_EVENT_CLICKED, NULL);
    assert(!strcmp(lv_textarea_get_text(voice_textarea), "你好abc，世"));
    assert(lv_textarea_get_cursor_pos(voice_textarea) == 7);
    lv_obj_send_event(voice_back, LV_EVENT_CLICKED, NULL);
    assert(!strcmp(lv_textarea_get_text(voice_textarea), "你好abc，"));
    ui_dsh_monitor_append_voice_text("世界");
    assert(!strcmp(lv_textarea_get_text(voice_textarea), "你好abc，世界"));
    assert(lv_textarea_get_cursor_pos(voice_textarea) == 8);

    /* 关闭语音模式不丢失草稿；重新打开仍保留并可在末尾继续追加。 */
    lv_obj_send_event(voice_overlay, LV_EVENT_CLICKED, NULL);
    assert(!s_voice_mode);
    assert(lv_obj_has_flag(voice_overlay, LV_OBJ_FLAG_HIDDEN));
    advance_anim();
    assert(lv_obj_get_x(stop) == DSH_STOP_SHOWN_X);
    assert(s_btn_kind == BTN_KIND_MIC);
    ui_dsh_monitor_append_voice_text("关闭期间不写入");
    assert(!strcmp(s_voice_text, "你好abc，世界"));
    lv_obj_send_event(stop, LV_EVENT_CLICKED, NULL);
    advance_anim();
    assert(s_voice_mode);
    assert(!strcmp(lv_textarea_get_text(voice_textarea), "你好abc，世界"));
    assert(lv_textarea_get_cursor_pos(voice_textarea) == 8);
    assert(!lv_obj_has_state(voice_back, LV_STATE_DISABLED));
    assert(!lv_obj_has_state(voice_send, LV_STATE_DISABLED));
    ui_dsh_monitor_append_voice_text("第二段");
    assert(!strcmp(lv_textarea_get_text(voice_textarea),
                   "你好abc，世界第二段"));
    assert(lv_textarea_get_cursor_pos(voice_textarea) == 11);

    /* 发送成功：回调收到完整衔接文本，清空草稿并动画返回。 */
    lv_obj_send_event(voice_send, LV_EVENT_CLICKED, NULL);
    assert(send_count == 1 &&
           !strcmp(send_text, "你好abc，世界第二段"));
    assert(s_voice_sending);
    assert(lv_obj_has_state(voice_send, LV_STATE_DISABLED));
    ui_dsh_monitor_voice_sent(true, NULL);
    assert(!s_voice_mode);
    assert(lv_obj_has_flag(voice_overlay, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_has_flag(voice_back, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_has_flag(voice_send, LV_OBJ_FLAG_HIDDEN));
    advance_anim();
    assert(lv_obj_has_flag(voice_input, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_get_x(stop) == DSH_STOP_SHOWN_X);
    assert(lv_obj_get_y(stop) == DSH_STOP_Y);
    assert(s_btn_pose == BTN_POSE_SHOWN && s_btn_kind == BTN_KIND_MIC);
    assert(s_voice_text[0] == '\0');
    assert(!strcmp(lv_textarea_get_text(voice_textarea), ""));

    /* 发送失败：保留文字并显示错误；点击外部区域关闭但草稿仍在。 */
    lv_obj_send_event(stop, LV_EVENT_CLICKED, NULL);
    advance_anim();
    assert(s_voice_mode);
    ui_dsh_monitor_append_voice_text("保留内容");
    lv_obj_send_event(voice_send, LV_EVENT_CLICKED, NULL);
    assert(send_count == 2);
    ui_dsh_monitor_voice_sent(false, "发送失败测试");
    assert(s_voice_mode && !s_voice_sending);
    assert(!strcmp(lv_textarea_get_text(voice_textarea), "保留内容"));
    assert(!strcmp(lv_label_get_text(s_voice_hint_label), "发送失败测试"));
    assert(!lv_obj_has_state(voice_send, LV_STATE_DISABLED));
    lv_obj_send_event(voice_overlay, LV_EVENT_CLICKED, NULL);
    assert(!s_voice_mode);
    advance_anim();
    assert(lv_obj_get_x(stop) == DSH_STOP_SHOWN_X);
    assert(s_btn_kind == BTN_KIND_MIC);
    assert(!strcmp(s_voice_text, "保留内容"));

    /* 录音中点击外部：触发 VOICE_CANCEL 并关闭，已有草稿仍保留。 */
    lv_obj_send_event(stop, LV_EVENT_CLICKED, NULL);
    advance_anim();
    assert(s_voice_mode);
    assert(!strcmp(lv_textarea_get_text(voice_textarea), "保留内容"));
    lv_obj_send_event(stop, LV_EVENT_PRESSED, NULL);
    assert(s_voice_recording);
    unsigned before_vcancel = voice_cancel_count;
    lv_obj_send_event(voice_overlay, LV_EVENT_CLICKED, NULL);
    assert(!s_voice_mode && !s_voice_recording);
    assert(voice_cancel_count == before_vcancel + 1);
    assert(!strcmp(s_voice_text, "保留内容"));
    advance_anim();
    assert(lv_obj_get_x(stop) == DSH_STOP_SHOWN_X);

    /* 空闲话筒 → 运行停止：先向右滑出，屏幕外换图标，再向左滑回原位。 */
    ui_dsh_monitor_set_stop_enabled(true);
    ui_dsh_monitor_set_controls(true, false);
    assert(s_btn_phase == BTN_PHASE_SWAP_OUT);
    advance_anim();
    assert(s_btn_kind == BTN_KIND_STOP);
    assert(lv_obj_has_flag(mic_icon, LV_OBJ_FLAG_HIDDEN));
    assert(!lv_obj_has_flag(stop_icon, LV_OBJ_FLAG_HIDDEN));
    advance_anim();
    assert(s_btn_phase == BTN_PHASE_IDLE && s_btn_pose == BTN_POSE_SHOWN);
    assert(lv_obj_get_x(stop) == DSH_STOP_SHOWN_X);
    assert(lv_obj_get_y(stop) == DSH_STOP_Y);

    /* 停止 → 空闲话筒：反向两段切换。 */
    ui_dsh_monitor_set_controls(false, true);
    assert(s_btn_phase == BTN_PHASE_SWAP_OUT);
    advance_anim();
    assert(s_btn_kind == BTN_KIND_MIC);
    advance_anim();
    assert(s_btn_phase == BTN_PHASE_IDLE && s_btn_kind == BTN_KIND_MIC);
    assert(lv_obj_get_x(stop) == DSH_STOP_SHOWN_X);
    assert(!lv_obj_has_flag(mic_icon, LV_OBJ_FLAG_HIDDEN));

    /* 语音模式中任务开始运行：收起并切到停止键；关闭后草稿仍保留，
     * 迟到的发送成功结果（模式已关闭）才清空草稿。 */
    lv_obj_send_event(stop, LV_EVENT_CLICKED, NULL);
    advance_anim();
    assert(s_voice_mode);
    assert(!strcmp(lv_textarea_get_text(voice_textarea), "保留内容"));
    ui_dsh_monitor_set_controls(true, false);
    assert(!s_voice_mode);
    assert(!strcmp(s_voice_text, "保留内容"));
    assert(s_btn_phase == BTN_PHASE_SWAP_OUT);
    advance_anim();
    assert(s_btn_kind == BTN_KIND_STOP);
    advance_anim();
    assert(lv_obj_get_x(stop) == DSH_STOP_SHOWN_X && s_btn_kind == BTN_KIND_STOP);
    ui_dsh_monitor_voice_sent(true, NULL);
    assert(s_voice_text[0] == '\0');
    assert(!strcmp(lv_textarea_get_text(voice_textarea), ""));

    /* 锁屏/离开模式会立即收起语音输入并复位按钮，但保留草稿。 */
    ui_dsh_monitor_set_controls(false, true);
    advance_anim();
    advance_anim();
    lv_obj_send_event(stop, LV_EVENT_CLICKED, NULL);
    advance_anim();
    assert(s_voice_mode);
    assert(!strcmp(lv_textarea_get_text(voice_textarea), ""));
    ui_dsh_monitor_append_voice_text("锁屏草稿");
    ui_dsh_monitor_close_for_lock();
    assert(!s_voice_mode);
    assert(lv_obj_has_flag(voice_overlay, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_has_flag(voice_input, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_get_x(stop) == DSH_STOP_SHOWN_X);
    assert(s_btn_kind == BTN_KIND_MIC);
    assert(!strcmp(s_voice_text, "锁屏草稿"));

    /* 锁屏后重新进入：草稿与光标位置恢复；全部退格后恢复为空/禁用态。 */
    lv_obj_send_event(stop, LV_EVENT_CLICKED, NULL);
    advance_anim();
    assert(s_voice_mode);
    assert(!strcmp(lv_textarea_get_text(voice_textarea), "锁屏草稿"));
    assert(lv_textarea_get_cursor_pos(voice_textarea) == 4);
    for (unsigned i = 0; i < 4; ++i)
        lv_obj_send_event(voice_back, LV_EVENT_CLICKED, NULL);
    assert(!strcmp(lv_textarea_get_text(voice_textarea), ""));
    assert(lv_obj_has_state(voice_back, LV_STATE_DISABLED));
    assert(lv_obj_has_state(voice_send, LV_STATE_DISABLED));

    /* 追加长度上限：按 UTF-8 边界截断，不追加半个汉字；满后忽略新文字。 */
    char big[1022];
    memset(big, 'a', 1021);
    big[1021] = '\0';
    ui_dsh_monitor_append_voice_text(big);
    assert(strlen(lv_textarea_get_text(voice_textarea)) == 1021);
    assert(lv_textarea_get_cursor_pos(voice_textarea) == 1021);
    ui_dsh_monitor_append_voice_text("你好");
    assert(strlen(s_voice_text) == 1024);
    assert(strlen(lv_textarea_get_text(voice_textarea)) == 1024);
    assert(!strcmp(s_voice_text + 1021, "你"));
    assert(lv_textarea_get_cursor_pos(voice_textarea) == 1022);
    ui_dsh_monitor_append_voice_text("好");
    assert(strlen(s_voice_text) == 1024);
    assert(!strcmp(s_voice_text + 1021, "你"));
    lv_obj_send_event(voice_overlay, LV_EVENT_CLICKED, NULL);
    assert(!s_voice_mode);
    advance_anim();
    assert(!strcmp(s_voice_text + 1021, "你"));

    /* 麦克风拔出：话筒键隐藏，无法进入语音模式。 */
    ui_dsh_monitor_set_microphone_present(false);
    advance_anim();
    assert(lv_obj_get_x(stop) == DSH_STOP_HIDDEN_X);

    lv_deinit();
    puts("ALL DSH MONITOR UI TESTS PASSED");
    return 0;
}
