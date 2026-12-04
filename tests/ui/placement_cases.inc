/* Exercise the firmware through LVGL's pointer driver and RGB565 framebuffer. */
static const char *const map_rows[] = {"按键在上时", "按键在左时", "按键在右时"};

static void check_settings(orientation_mode_t mode) {
    static const char *const display[][9] = {
        [MODE_FIXED] = {"摆放模式", "固定方向", "亮度", "自动熄屏", "低亮时钟", "省电模式"},
        [MODE_ROTATE] = {"摆放模式", "亮度", "自动熄屏", "低亮时钟", "省电模式"},
        [MODE_EDGE_PAGES] = {"摆放模式", "按键在上时", "按键在左时", "按键在右时", "亮度", "自动熄屏", "低亮时钟", "省电模式"},
    };
    static const char *const connection[] = {"手机管理", "九点触控", NULL};
    static const char *const market[] = {"快照数据源", "刷新间隔", "涨跌颜色", "自选排序", NULL};
    const struct { const char *heading; const char *const *rows; } groups[] = {
        {"摆放与显示", display[mode]}, {"连接与管理", connection}, {"行情偏好", market},
    };
    CHECK(cfg.mode == mode && page == PAGE_SETTINGS && !active_sectors);
    lv_obj_t *body = scroll_body(find_action(screen, "摆放模式"));
    CHECK(body && !!find_action(body, "固定方向") == (mode == MODE_FIXED));
    for (int i = 0; i < 3; ++i) CHECK(!!find_action(body, map_rows[i]) == (mode == MODE_EDGE_PAGES));
    int y = bounds(body).y1 - lv_obj_get_scroll_y(body);
    for (size_t g = 0; g < sizeof(groups) / sizeof(groups[0]); ++g) {
        lv_obj_t *heading = find_label(body, groups[g].heading);
        lv_area_t h = bounds(heading);
        CHECK(!action_of(heading) && h.y1 >= y && h.y2 < y + 32);
        y += 32;
        for (const char *const *title = groups[g].rows; *title; ++title) {
            lv_area_t row = bounds(find_action(body, *title));
            CHECK(row.y1 == y && lv_area_get_height(&row) == 50);
            y += 50;
        }
        y += D_SETTINGS_GROUP_GAP;
    }
}

static void check_mode_cards(orientation_mode_t mode) {
    const char *names[] = {"固定方向", "随摆放旋转", "换边选页"};
    const char *hints[] = {"怎么摆都不变", "页面不变", "那一边设好的页面"};
    lv_area_t view = bounds(scroll_body(find_action(screen, names[0])));
    int previous_bottom = view.y1 - 1;
    for (int i = 0; i < 3; ++i) {
        lv_obj_t *row = find_action(screen, names[i]);
        CHECK(row);
        lv_obj_t *title = find_label(row, names[i]), *hint = find_label(row, hints[i]);
        lv_area_t card = bounds(row), line = bounds(hint);
        CHECK(card.y1 > previous_bottom && card.y2 <= view.y2);
        CHECK(line.y1 > bounds(title).y2 && line.y2 <= card.y2 && line.x1 >= card.x1 && line.x2 <= card.x2);
        previous_bottom = card.y2;
        lv_point_t size;
        lv_text_get_size(&size, lv_label_get_text(hint), &dash_font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        CHECK(size.x <= lv_area_get_width(&line) && size.y <= lv_area_get_height(&line));
        bool selected_mode = i == (int)mode;
        CHECK(!!find_label(row, "已选") == selected_mode);
        uint16_t fill = lv_color_to_u16(lv_color_hex(selected_mode ? 0x302b1a : D_SURFACE));
        CHECK(frame[card.y1 + 40][card.x1 + 4] == fill);
        unsigned ink = 0;
        for (int y = line.y1; y <= line.y2; ++y)
            for (int x = line.x1; x <= line.x2; ++x) ink += frame[y][x] != fill;
        CHECK(ink > 200);
    }
}

static void check_body_space(lv_obj_t *child, bool tabs) {
    lv_obj_t *body = scroll_body(child), *parent = lv_obj_get_parent(body);
    lv_area_t r = bounds(body);
    CHECK(r.x1 == D_BODY_X && r.x2 == D_SCREEN_SIZE - D_BODY_X - 1 && r.y1 == D_BODY_Y);
    CHECK(r.y2 == (tabs ? D_BODY_Y + D_BODY_H : D_DETAIL_BOTTOM) - 1);
    for (unsigned i = 0; i < lv_obj_get_child_count(parent); ++i) {
        lv_obj_t *o = lv_obj_get_child(parent, i);
        /* Include hidden and empty frame labels so merely hiding the old hint still fails. */
        if (lv_obj_check_type(o, &lv_label_class)) CHECK(bounds(o).y1 < r.y1);
    }
    lv_obj_t *nav = find_action(screen, "时钟");
    CHECK(!!nav == tabs);
    if (tabs) {
        lv_area_t bar = bounds(lv_obj_get_parent(nav));
        CHECK(bar.y1 == D_FOOTER_Y && bar.y1 - r.y2 == 5 && lv_area_get_height(&bar) == D_FOOTER_H);
        CHECK(bar.y1 > 422 && bar.y2 < D_SCREEN_SIZE);
    } else CHECK(r.y2 >= 457 && r.y2 < D_SCREEN_SIZE);
}

static void four_edge_layout(void) {
    for (int side = EDGE_TOP; side <= EDGE_BOTTOM; ++side) {
        orient((key_edge_t)side);
        CHECK(edge == (key_edge_t)side);
        key(INPUT_HOME);
        check_body_space(find_action(screen, dash_indices[0].name), true);
        tap_action(dash_indices[0].name);
        check_body_space(find_action(screen, "分时"), false);
        key(INPUT_NEXT); CHECK(active_period == PERIOD_DAY);
        key(INPUT_BACK); CHECK(page == PAGE_MARKET);
        tap_action("设置");
        tap_action("摆放模式");
        check_body_space(find_action(screen, "随摆放旋转"), false);
        key(INPUT_NEXT); CHECK(find_action(screen, "自动熄屏"));
    }
}

static void phone_wins_replace(void) { phone_mode(MODE_ROTATE); }

static void placement_cases(const char *frames) {
    net.wifi_configured = net.online = true;
    strcpy(net.address, "10.0.0.7");
    CHECK(dash_ui_start() == ESP_OK);
    pump(800);
    tap_action("设置");
    for (int mode = MODE_FIXED; mode <= MODE_EDGE_PAGES; ++mode) {
        check_settings(mode);
        pump(3000);
        if (frames && mode == MODE_FIXED) snapshot(frames, "settings-overview");
        tap_action("摆放模式");
        check_mode_cards(mode);
        unsigned settled = flushes;
        pump(2200);
        CHECK(flushes == settled);
        lv_area_t first = bounds(find_action(screen, "固定方向"));
        lv_area_t last = bounds(find_action(screen, "换边选页"));
        swipe(first.x1 + 90, last.y1 + 25, first.x1 + 90, first.y1 + 25);
        check_mode_cards(mode);  /* All three cards fit, dragging selects none. */
        if (mode == MODE_FIXED) {
            lv_area_t card = bounds(find_action(screen, "随摆放旋转"));
            tap(card.x2 - 7, card.y2 - 7);  /* bottom-right padding */
        } else if (mode == MODE_ROTATE) tap_label("那一边设好的页面");
        else tap_action("返回");
    }
    tap_action(map_rows[1]);
    tap_action("时钟");
    CHECK(cfg.edge_page[EDGE_LEFT] == PAGE_CLOCK && saves == 3);
    page_t saved_map[4];
    memcpy(saved_map, cfg.edge_page, sizeof(saved_map));
    tap_action(map_rows[0]);
    phone_mode(MODE_FIXED); pump(800);  /* open mapping is no longer applicable */
    check_settings(MODE_FIXED);
    tap_action("固定方向");
    phone_mode(MODE_ROTATE); pump(800);  /* likewise the fixed-direction picker */
    check_settings(MODE_ROTATE);
    tap_action("摆放模式");
    phone_mode(MODE_FIXED); pump(800);   /* an applicable picker stays open */
    check_mode_cards(MODE_FIXED);
    swipe(12, 185, 155, 185);
    check_settings(MODE_FIXED);
    tap_action("固定方向");
    tap_action("按键在右");
    CHECK(edge == EDGE_RIGHT && any("确认并锁定方向"));
    before_replace = phone_wins_replace;  /* phone commits between read and compare-and-save */
    tap_label("确认并锁定方向");
    check_settings(MODE_ROTATE);
    CHECK(edge == EDGE_TOP && cfg.edge == EDGE_TOP && saves == 3);

    phone_mode(MODE_EDGE_PAGES); pump(800);
    tap_action(map_rows[2]);
    lv_area_t choice = reveal(find_action(screen, "大盘"));
    touch(choice.x1 + 40, choice.y1 + 12, LV_INDEV_STATE_PRESSED);
    phone_mode(MODE_ROTATE);
    touch(choice.x1 + 40, choice.y1 + 12, LV_INDEV_STATE_RELEASED);
    check_settings(MODE_ROTATE);        /* stale release cannot write a hidden mapping */
    CHECK(saves == 3 && !memcmp(saved_map, cfg.edge_page, sizeof(saved_map)));
    phone_mode(MODE_EDGE_PAGES); pump(800);
    lv_area_t old_row = reveal(find_action(screen, map_rows[2]));
    touch(old_row.x1 + 40, old_row.y1 + 25, LV_INDEV_STATE_PRESSED);
    phone_mode(MODE_FIXED);
    touch(old_row.x1 + 40, old_row.y1 + 25, LV_INDEV_STATE_RELEASED);
    check_settings(MODE_FIXED);        /* the relocated row does not open on release */

    int before = reveal(find_action(screen, "摆放模式")).y1;
    swipe(200, 270, 200, 246);
    int scrolled = bounds(find_action(screen, "摆放模式")).y1;
    CHECK(scrolled == before - 24);
    tap_action("摆放模式");
    tap_action("返回");
    CHECK(bounds(find_action(screen, "摆放模式")).y1 == scrolled);
    phone_mode(MODE_EDGE_PAGES); pump(800);
    reveal(find_label(screen, "电源"));
    phone_mode(MODE_ROTATE); pump(800);
    lv_obj_t *body = scroll_body(find_action(screen, "摆放模式"));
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
    four_edge_layout();
    puts("PASS four orientations share the expanded list, navigation, detail and menu bounds; placement, scrolling and hardware keys");
}
