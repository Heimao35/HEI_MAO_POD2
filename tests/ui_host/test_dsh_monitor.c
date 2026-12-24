/* DSH 监控页面回归：真实 LVGL + 生产 ui_dsh_monitor.c / ui_common.c。
 *
 * 覆盖 v5 分页转录 UI：
 *   - 页面深色不透明背景、固定 11 行窗口、标题/总体状态/停止键；
 *   - 两页 PSRAM 缓冲、文本角色连续拼接/折行、步骤行与 detail 缩进摘要行；
 *   - 步骤增量更新（状态/耗时/detail 增删/新步骤追加）、本地 running 计时；
 *   - 用户消息右对齐、步骤/回答左对齐；
 *   - 右侧停止键默认隐藏、非空闲滑入/空闲滑出动画与加高后的内容区；
 *   - 加载占位、“有新内容”徽标、边界页请求回调与跟随最新页；
 *   - 页缓存换页（插入旧页）时保持阅读锚点；
 *   - 审批弹窗与配对确认弹窗原有行为。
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
    assert(lv_obj_get_style_bg_opa(page, 0) == LV_OPA_COVER);
    assert(lv_color_eq(lv_obj_get_style_bg_color(page, 0), UI_COLOR_PAGE_BG));
    assert(lv_obj_has_flag(page, LV_OBJ_FLAG_EVENT_BUBBLE));
    assert(lv_obj_has_flag(page, LV_OBJ_FLAG_HIDDEN));
    assert(lv_obj_get_child_count(page) == 7);

    lv_obj_t *title = lv_obj_get_child(page, 0);
    lv_obj_t *status = lv_obj_get_child(page, 1);
    lv_obj_t *list = lv_obj_get_child(page, 2);
    lv_obj_t *rows_layer = lv_obj_get_child(page, 3);
    lv_obj_t *loading = lv_obj_get_child(page, 4);
    lv_obj_t *new_hint = lv_obj_get_child(page, 5);
    lv_obj_t *stop = lv_obj_get_child(page, 6);
    assert(lv_obj_check_type(title, &lv_label_class));
    assert(lv_obj_check_type(status, &lv_label_class));
    assert(lv_obj_check_type(list, &lv_obj_class));
    assert(lv_obj_check_type(rows_layer, &lv_obj_class));
    assert(!strcmp(lv_label_get_text(title), "未连接"));
    assert(!strcmp(lv_label_get_text(status), "等待连接"));
    assert(lv_obj_get_style_text_font(title, 0) == ui_font_18());
    assert(lv_obj_get_style_text_font(status, 0) == ui_font_18());
    assert(lv_obj_get_width(status) == 400 && lv_obj_get_height(status) == 22);
    assert(lv_obj_get_width(list) == 400 && lv_obj_get_height(list) == 342);
    assert(lv_obj_get_child_count(list) == 1);
    assert(lv_obj_get_width(rows_layer) == 392 &&
           lv_obj_get_height(rows_layer) == 336);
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
    assert(s_page_slots != NULL);
    assert(s_ui_page_count == 0);

    assert(lv_obj_get_width(stop) == 84 && lv_obj_get_height(stop) == 84);
    assert(lv_obj_get_style_radius(stop, 0) == LV_RADIUS_CIRCLE);
    assert(lv_obj_get_style_bg_opa(stop, 0) == LV_OPA_COVER);
    assert(lv_obj_get_style_border_width(stop, 0) == 0);
    assert(lv_obj_has_flag(stop, LV_OBJ_FLAG_CLICKABLE));
    assert(lv_obj_has_flag(stop, LV_OBJ_FLAG_USER_1));
    assert(lv_obj_get_child_count(stop) == 1);
    lv_obj_t *stop_icon = lv_obj_get_child(stop, 0);
    assert(lv_obj_get_width(stop_icon) == 28 && lv_obj_get_height(stop_icon) == 22);
    assert(lv_obj_get_style_radius(stop_icon, 0) == 6);

    lv_obj_remove_flag(page, LV_OBJ_FLAG_HIDDEN);
    lv_obj_update_layout(lv_screen_active());
    lv_area_t area, list_area, rows_area;
    assert(lv_obj_get_style_x(stop, 0) == DSH_STOP_HIDDEN_X);
    assert(lv_obj_get_style_y(stop, 0) == DSH_STOP_Y);
    assert(!s_stop_visible);

    ui_dsh_monitor_set_action_callback(on_action);
    ui_dsh_monitor_set_view_callback(on_view);
    ui_dsh_monitor_set_session_title("修复构建脚本");
    ui_dsh_monitor_set_task_status("运行命令");
    assert(!strcmp(lv_label_get_text(title), "修复构建脚本"));
    assert(!strcmp(lv_label_get_text(status), "运行命令"));
    ui_dsh_monitor_set_session_title(NULL);
    ui_dsh_monitor_set_task_status("");
    assert(!strcmp(lv_label_get_text(title), "未连接"));
    assert(!strcmp(lv_label_get_text(status), "等待连接"));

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
    assert(s_ui_pages[0]->line_count == 8);
    assert(s_ui_pages[1]->line_count == 2);

    assert(row_visible(rows_layer, 0) && row_visible(rows_layer, 9));
    assert(!row_visible(rows_layer, 10));
    assert(!strcmp(row_text(rows_layer, 0), "用户消息"));
    assert(lv_obj_get_style_text_align(lv_obj_get_child(rows_layer, 0), 0) ==
           LV_TEXT_ALIGN_RIGHT);
    assert(lv_obj_get_style_text_align(lv_obj_get_child(rows_layer, 2), 0) ==
           LV_TEXT_ALIGN_RIGHT);
    assert(lv_obj_get_style_text_align(lv_obj_get_child(rows_layer, 3), 0) ==
           LV_TEXT_ALIGN_LEFT);
    assert(lv_obj_get_style_text_align(lv_obj_get_child(rows_layer, 5), 0) ==
           LV_TEXT_ALIGN_LEFT);
    assert(lv_obj_get_style_text_align(lv_obj_get_child(rows_layer, 8), 0) ==
           LV_TEXT_ALIGN_LEFT);
    assert(row_visible(rows_layer, 1) && !strcmp(row_text(rows_layer, 1), ""));
    assert(!strcmp(row_text(rows_layer, 2), "第二段"));
    assert(!strcmp(row_text(rows_layer, 3), "已完成 思考 2.4s"));
    assert(!strcmp(row_text(rows_layer, 4), "运行中 运行命令 1.2s："));
    assert(lv_color_eq(lv_obj_get_style_text_color(
                           lv_obj_get_child(rows_layer, 4), 0),
                       UI_COLOR_TEXT));
    assert(!strcmp(row_text(rows_layer, 5),
                   "Get exact slot registration examples for global panel"));
    assert(row_x(rows_layer, 5) == 12);
    assert(lv_obj_get_width(lv_obj_get_child(rows_layer, 5)) == 380);
    assert(lv_color_eq(lv_obj_get_style_text_color(
                           lv_obj_get_child(rows_layer, 5), 0),
                       UI_COLOR_TEXT_MUTED));
    assert(!strcmp(row_text(rows_layer, 6), "失败 修改文件 0.8s："));
    assert(lv_color_eq(lv_obj_get_style_text_color(
                           lv_obj_get_child(rows_layer, 6), 0),
                       UI_COLOR_TEXT_SECONDARY));
    assert(!strcmp(row_text(rows_layer, 7), "运行失败摘要"));
    assert(row_x(rows_layer, 7) == 12);
    assert(!strcmp(row_text(rows_layer, 8), "第一段第二段")); /* 同角色连续拼接 */
    assert(!strcmp(row_text(rows_layer, 9), "第三行"));

    /* 本地 running 计时只刷新可见首行，摘要行保持不变。 */
    lv_tick_inc(300);
    refresh_visible_rows();
    assert(!strcmp(row_text(rows_layer, 4), "运行中 运行命令 1.5s："));
    assert(!strcmp(row_text(rows_layer, 5),
                   "Get exact slot registration examples for global panel"));

    /* ---- 增量 upsert_step：状态/耗时/detail 增删/新步骤追加 ---- */
    ui_dsh_step_view_t sv = {
        .id = "tool:1", .label = "运行命令",
        .detail = "Get exact slot registration examples for global panel",
        .state = UI_DSH_STEP_DONE, .duration_ms = 2000, .page = 0,
    };
    ui_dsh_monitor_upsert_step(&sv);
    lv_obj_update_layout(lv_screen_active());
    assert(!strcmp(row_text(rows_layer, 4), "已完成 运行命令 2s："));
    assert(lv_color_eq(lv_obj_get_style_text_color(
                           lv_obj_get_child(rows_layer, 4), 0),
                       UI_COLOR_TEXT_SECONDARY));
    assert(!strcmp(row_text(rows_layer, 5),
                   "Get exact slot registration examples for global panel"));

    ui_dsh_step_view_t sv2 = {
        .id = "tool:2", .label = "修改文件", .detail = NULL,
        .state = UI_DSH_STEP_FAILED, .duration_ms = 800, .page = 0,
    };
    ui_dsh_monitor_upsert_step(&sv2);
    lv_obj_update_layout(lv_screen_active());
    assert(s_ui_pages[0]->line_count == 7);
    assert(!strcmp(row_text(rows_layer, 6), "失败 修改文件 0.8s")); /* 无冒号 */
    assert(!strcmp(row_text(rows_layer, 7), "第一段第二段"));
    assert(!strcmp(row_text(rows_layer, 8), "第三行"));
    sv2.detail = "恢复摘要";
    ui_dsh_monitor_upsert_step(&sv2);
    lv_obj_update_layout(lv_screen_active());
    assert(s_ui_pages[0]->line_count == 8);
    assert(!strcmp(row_text(rows_layer, 6), "失败 修改文件 0.8s："));
    assert(!strcmp(row_text(rows_layer, 7), "恢复摘要"));
    assert(!strcmp(row_text(rows_layer, 8), "第一段第二段"));

    ui_dsh_step_view_t sv3 = {
        .id = "think:new", .label = "思考", .detail = NULL,
        .state = UI_DSH_STEP_RUNNING, .duration_ms = 0, .page = 0,
    };
    ui_dsh_monitor_upsert_step(&sv3);
    lv_obj_update_layout(lv_screen_active());
    assert(s_ui_pages[0]->step_count == 4);
    assert(s_ui_pages[0]->line_count == 9);
    lv_color_t lc;
    int32_t li = 0;
    lv_text_align_t la = LV_TEXT_ALIGN_LEFT;
    const char *last_p0 = get_line_content(8, &lc, &li, &la);
    assert(last_p0 && !strcmp(last_p0, "运行中 思考 0.0s"));
    assert(li == 0);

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
        assert(lv_obj_get_child_count(page) == 7);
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
