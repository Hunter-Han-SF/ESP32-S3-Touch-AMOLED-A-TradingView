/* Exercise the firmware through LVGL's pointer driver and RGB565 framebuffer. */
static const char *const map_rows[] = {"USB-C 边朝下", "按键在左时", "按键在右时"};

static lv_area_t bounds(lv_obj_t *o) {
    lv_area_t a;
    CHECK(o);
    lv_obj_get_coords(o, &a);
    return a;
}

/* Match the row title. In fixed mode its name is also the preceding row's value. */
static lv_obj_t *setting_row(const char *name) {
    lv_obj_t *source = find_label(screen, "快照数据源");
    CHECK(source && any("摆放模式"));
    lv_obj_t *body = lv_obj_get_parent(lv_obj_get_parent(source));
    for (unsigned i = 0; i < lv_obj_get_child_count(body); ++i) {
        lv_obj_t *row = lv_obj_get_child(body, i);
        lv_obj_t *title = lv_obj_get_child(row, 0);
        if (title && !strcmp(lv_label_get_text(title), name)) return row;
    }
    return NULL;
}

static void check_settings(orientation_mode_t mode) {
    CHECK(cfg.mode == mode && page == PAGE_SETTINGS);
    CHECK(!!setting_row("固定方向") == (mode == MODE_FIXED));
    for (int i = 0; i < 3; ++i) CHECK(!!setting_row(map_rows[i]) == (mode == MODE_EDGE_PAGES));
    int stride = bounds(setting_row("摆放模式")).y1 - bounds(setting_row("手机管理")).y1;
    int count = mode == MODE_FIXED ? 1 : mode == MODE_EDGE_PAGES ? 3 : 0;
    CHECK(bounds(setting_row("快照数据源")).y1 - bounds(setting_row("摆放模式")).y1 == stride * (1 + count));
}

static void check_mode_cards(orientation_mode_t mode) {
    const char *names[] = {"固定方向", "随摆放旋转", "换边选页"};
    const char *hints[] = {"怎么摆都不变", "页面不变", "那一边设好的页面"};
    int previous_bottom = 51;
    for (int i = 0; i < 3; ++i) {
        lv_obj_t *title = find_label(screen, names[i]);
        CHECK(title);
        lv_obj_t *row = lv_obj_get_parent(title), *hint = find_label(row, hints[i]);
        lv_area_t card = bounds(row), line = bounds(hint);
        CHECK(card.y1 > previous_bottom && card.y2 <= bounds(lv_obj_get_parent(row)).y2);
        CHECK(line.y1 > bounds(title).y2 && line.y2 <= card.y2 && line.x1 >= card.x1 && line.x2 <= card.x2);
        previous_bottom = card.y2;
        lv_point_t size;
        lv_text_get_size(&size, lv_label_get_text(hint), &dash_font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        CHECK(size.x <= lv_area_get_width(&line) && size.y <= lv_area_get_height(&line));
        bool selected_mode = i == (int)mode;
        CHECK(!!find_label(row, "已选") == selected_mode);
        uint16_t fill = lv_color_to_u16(lv_color_hex(selected_mode ? 0x302b1a : 0x141419));
        CHECK(frame[card.y1 + 40][card.x1 + 4] == fill);
        unsigned ink = 0;
        for (int y = line.y1; y <= line.y2; ++y)
            for (int x = line.x1; x <= line.x2; ++x) ink += frame[y][x] != fill;
        CHECK(ink > 200);
    }
}

static void phone_wins_replace(void) { phone_mode(MODE_ROTATE); }

static void placement_cases(const char *frames) {
    net.wifi_configured = net.online = true;
    strcpy(net.address, "10.0.0.7");
    CHECK(dash_ui_start() == ESP_OK);
    pump(800);
    tap_label("设置");
    const char *mode_frames[] = {"settings-fixed", "settings-rotate", "settings-edge-pages"};
    for (int mode = MODE_FIXED; mode <= MODE_EDGE_PAGES; ++mode) {
        check_settings(mode);
        pump(3000);
        if (frames) snapshot(frames, mode_frames[mode]);
        tap_label("摆放模式");
        check_mode_cards(mode);
        if (frames && mode == MODE_FIXED) snapshot(frames, "placement-modes");
        unsigned settled = flushes;
        pump(2200);
        CHECK(flushes == settled);
        swipe(210, 320, 210, 110);  /* All three cards fit, dragging selects none. */
        check_mode_cards(mode);
        if (mode == MODE_FIXED) tap(444, 255);  /* bottom-right padding of the second card */
        else if (mode == MODE_ROTATE) tap_label("那一边设好的页面");
        else tap_label("返回");
    }
    tap_label(map_rows[1]);
    tap_label("时钟");
    CHECK(cfg.edge_page[EDGE_LEFT] == PAGE_CLOCK && saves == 3);
    page_t saved_map[4];
    memcpy(saved_map, cfg.edge_page, sizeof(saved_map));
    tap_label(map_rows[0]);
    phone_mode(MODE_FIXED); pump(800);  /* open mapping is no longer applicable */
    check_settings(MODE_FIXED);
    lv_area_t fixed = bounds(setting_row("固定方向"));
    tap(180, fixed.y1 + 20);
    phone_mode(MODE_ROTATE); pump(800);  /* likewise the fixed-direction picker */
    check_settings(MODE_ROTATE);
    tap_label("摆放模式");
    phone_mode(MODE_FIXED); pump(800);   /* an applicable picker stays open */
    check_mode_cards(MODE_FIXED);
    swipe(12, 185, 155, 185);
    check_settings(MODE_FIXED);
    tap(180, fixed.y1 + 20);
    tap_label("按键在右");
    CHECK(edge == EDGE_RIGHT && any("确认并锁定方向"));
    before_replace = phone_wins_replace;  /* phone commits between read and compare-and-save */
    tap_label("确认并锁定方向");
    check_settings(MODE_ROTATE);
    CHECK(edge == EDGE_TOP && cfg.edge == EDGE_TOP && saves == 3);

    phone_mode(MODE_EDGE_PAGES); pump(800);
    tap_label(map_rows[2]);
    lv_area_t choice = bounds(find_label(screen, "大盘"));
    touch(200, choice.y1 + 12, LV_INDEV_STATE_PRESSED);
    phone_mode(MODE_ROTATE);
    touch(200, choice.y1 + 12, LV_INDEV_STATE_RELEASED);
    check_settings(MODE_ROTATE);        /* stale release cannot write a hidden mapping */
    CHECK(saves == 3 && !memcmp(saved_map, cfg.edge_page, sizeof(saved_map)));
    phone_mode(MODE_EDGE_PAGES); pump(800);
    lv_area_t old_row = bounds(setting_row(map_rows[2]));
    touch(170, old_row.y1 + 25, LV_INDEV_STATE_PRESSED);
    phone_mode(MODE_FIXED);
    touch(170, old_row.y1 + 25, LV_INDEV_STATE_RELEASED);
    check_settings(MODE_FIXED);        /* the relocated row does not open on release */

    swipe(200, 270, 200, 230);
    int scrolled = bounds(setting_row("摆放模式")).y1;
    tap_label("摆放模式");
    tap_label("返回");
    CHECK(bounds(setting_row("摆放模式")).y1 == scrolled);
    phone_mode(MODE_EDGE_PAGES); pump(800);
    for (int i = 0; i < 4; ++i) swipe(210, 365, 210, 75);
    phone_mode(MODE_ROTATE); pump(800);
    lv_obj_t *body = lv_obj_get_parent(setting_row("摆放模式"));
    CHECK(lv_obj_get_scroll_y(body) > 0 && lv_obj_get_scroll_bottom(body) == 0);
    key(INPUT_HOME);
    phone_mode(MODE_FIXED); pump(800);
    phone_mode(MODE_ROTATE);  /* the sensor may deliver its sole stable sample before the UI polls */
    orient(EDGE_RIGHT);
    CHECK(page == PAGE_MARKET && edge == EDGE_RIGHT);
    phone_mode(MODE_EDGE_PAGES); pump(800);
    orient(EDGE_LEFT);
    CHECK(page == PAGE_CLOCK && edge == EDGE_LEFT);
    orient(EDGE_BOTTOM);
    CHECK(page == PAGE_CLOCK && edge == EDGE_BOTTOM);
    touch(8, 170, LV_INDEV_STATE_PRESSED);
    dash_ui_input(INPUT_EDGE, EDGE_RIGHT);
    pump(60);
    phone_mode(MODE_ROTATE);
    touch(8, 170, LV_INDEV_STATE_RELEASED);
    CHECK(page == PAGE_CLOCK && edge == EDGE_BOTTOM);
    pump(800);
    CHECK(page == PAGE_CLOCK && edge == EDGE_RIGHT); /* delayed rotation, no stale page change */
    CHECK(!memcmp(saved_map, cfg.edge_page, sizeof(saved_map)));
    puts("PASS placement rows, card ink and hit areas, idle frames, scroll/back, phone sync and conflicting saves");
}
