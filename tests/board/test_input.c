/* Host regression for the functions used by the device polling task. */
#include <assert.h>
#include <stdio.h>
#include "board_logic.h"

static unsigned feed(board_pose_t *p, uint32_t *ms, float x, float y, float z,
                     unsigned count, key_edge_t expected)
{
    unsigned events = 0;
    for (unsigned i = 0; i < count; ++i, *ms += 40) {
        key_edge_t edge;
        if (board_pose_sample(p, *ms, x, y, z, &edge)) {
            assert(edge == expected);
            ++events;
        }
    }
    return events;
}

static void test_pose(void)
{
    board_pose_t p = {0};
    uint32_t ms = UINT32_MAX - 200;
    assert(feed(&p, &ms, 0, 1, 0, 15, EDGE_TOP) == 0);
    assert(feed(&p, &ms, 0, 1, 0, 100, EDGE_TOP) == 1);
    assert(feed(&p, &ms, 0, 0, 1, 80, EDGE_TOP) == 0);
    assert(feed(&p, &ms, 0, 1, 0, 20, EDGE_TOP) == 0);
    assert(feed(&p, &ms, 0.7f, 0.7f, 0, 20, EDGE_LEFT) == 0);
    assert(feed(&p, &ms, -1, 0, 0, 15, EDGE_RIGHT) == 0);
    board_pose_interrupt(&p); /* Touch or I2C failure restarts dwell. */
    assert(feed(&p, &ms, -1, 0, 0, 15, EDGE_RIGHT) == 0);
    ms += 300; /* A stale sample can't complete dwell. */
    assert(feed(&p, &ms, -1, 0, 0, 15, EDGE_RIGHT) == 0);
    assert(feed(&p, &ms, NAN, 0, 0, 1, EDGE_RIGHT) == 0);
    assert(feed(&p, &ms, -1, 0, 0, 15, EDGE_RIGHT) == 0);
    assert(feed(&p, &ms, 2, 0, 0, 1, EDGE_RIGHT) == 0);
    assert(feed(&p, &ms, -1, 0, 0, 20, EDGE_RIGHT) == 1);
    assert(feed(&p, &ms, 0, -1, 0, 20, EDGE_BOTTOM) == 1);
    assert(feed(&p, &ms, 0.47f, 0, 0.88f, 25, EDGE_LEFT) == 0);
    assert(feed(&p, &ms, 0.62f, 0, 0.78f, 8, EDGE_LEFT) == 0);
    assert(feed(&p, &ms, 0.47f, 0, 0.88f, 25, EDGE_LEFT) == 1);
}

static void test_touch(void)
{
    const int marks[] = {0, 237, 479};
    for (size_t i = 0; i < 3; ++i) for (size_t j = 0; j < 3; ++j) {
        int32_t x = marks[i], y = marks[j];
        /* Physical location of this logical target with the keys on each edge. */
        int32_t points[][2] = {
            [EDGE_TOP] = {x, y}, [EDGE_LEFT] = {479 - y, x},
            [EDGE_RIGHT] = {y, 479 - x}, [EDGE_BOTTOM] = {479 - x, 479 - y},
        };
        for (key_edge_t e = EDGE_TOP; e <= EDGE_BOTTOM; ++e) {
            board_touch_rotate(board_image_turns(e), 479, &points[e][0], &points[e][1]);
            assert(points[e][0] == x && points[e][1] == y);
        }
    }
}

static void test_keys(void)
{
    board_key_t k = {0};
    assert(board_key_sample(&k, true, 10) == BOARD_KEY_IDLE);
    assert(board_key_sample(&k, false, 20) == BOARD_KEY_IDLE);
    assert(board_key_sample(&k, true, 30) == BOARD_KEY_IDLE);
    assert(board_key_sample(&k, true, 55) == BOARD_KEY_IDLE);
    assert(board_key_sample(&k, false, 620) == BOARD_KEY_IDLE);
    assert(board_key_sample(&k, false, 645) == BOARD_KEY_SHORT);
    assert(board_key_sample(&k, true, 700) == BOARD_KEY_IDLE);
    assert(board_key_sample(&k, true, 730) == BOARD_KEY_IDLE);
    assert(board_key_sample(&k, true, 1300) == BOARD_KEY_LONG);
    assert(board_key_sample(&k, true, 1500) == BOARD_KEY_IDLE);
    assert(board_key_sample(&k, false, 1520) == BOARD_KEY_IDLE);
    assert(board_key_sample(&k, false, 1550) == BOARD_KEY_IDLE);
}

static void test_edge_deadlines(void)
{
    board_key_t k = {0};
    uint32_t t = UINT32_MAX - 16;
    assert(board_key_due_in(&k, t) == UINT32_MAX);
    assert(board_key_edge(&k, true, t) == BOARD_KEY_IDLE);
    assert(board_key_due_in(&k, t + 24) == 1);
    assert(board_key_edge(&k, false, t + 24) == BOARD_KEY_IDLE); /* Too brief to debounce. */
    assert(board_key_due_in(&k, t + 25) == UINT32_MAX);

    /* The reader was blocked for an entire burst of taps. Only edge timestamps
     * are available, including a release just below the long-press threshold. */
    t += 100;
    assert(board_key_edge(&k, true, t) == BOARD_KEY_IDLE);
    assert(board_key_edge(&k, false, t + 599) == BOARD_KEY_IDLE);
    assert(board_key_edge(&k, true, t + 624) == BOARD_KEY_SHORT);
    assert(board_key_edge(&k, false, t + 715) == BOARD_KEY_IDLE);
    assert(board_key_due_in(&k, t + 739) == 1);
    assert(board_key_sample(&k, false, t + 740) == BOARD_KEY_SHORT);

    t += 900;
    assert(board_key_edge(&k, true, t) == BOARD_KEY_IDLE);
    assert(board_key_sample(&k, true, t + 25) == BOARD_KEY_IDLE);
    assert(board_key_due_in(&k, t + 599) == 1);
    assert(board_key_sample(&k, true, t + 600) == BOARD_KEY_LONG);
    assert(board_key_due_in(&k, t + 601) == UINT32_MAX);
    assert(board_key_edge(&k, false, t + 6000) == BOARD_KEY_IDLE);
    assert(board_key_sample(&k, false, t + 6025) == BOARD_KEY_IDLE);

    /* A bouncing release returns low exactly when the hold deadline expires. */
    t += 7000;
    assert(board_key_edge(&k, true, t) == BOARD_KEY_IDLE);
    assert(board_key_edge(&k, false, t + 599) == BOARD_KEY_IDLE);
    assert(board_key_edge(&k, true, t + 600) == BOARD_KEY_LONG);
    assert(board_key_edge(&k, false, t + 700) == BOARD_KEY_IDLE);
    assert(board_key_sample(&k, false, t + 725) == BOARD_KEY_IDLE);
}

static void test_key_across_sleep(void)
{
    board_key_stream_t s = {0};
    assert(board_key_input_edge(&s, true, 100, 1, 1) == BOARD_KEY_IDLE);
    assert(board_key_sample(&s.key, true, 125) == BOARD_KEY_IDLE);
    assert(board_key_input_edge(&s, false, 160, 1, 3) == BOARD_KEY_IDLE); /* Stale queued edge. */
    assert(board_key_input_edge(&s, true, 220, 2, 3) == BOARD_KEY_IDLE);  /* Pressed while dark. */
    assert(board_key_input_edge(&s, false, 800, 3, 3) == BOARD_KEY_IDLE);
    assert(board_key_sample(&s.key, false, 825) == BOARD_KEY_IDLE);
    assert(board_key_input_edge(&s, true, 900, 3, 3) == BOARD_KEY_IDLE);
    assert(board_key_input_edge(&s, false, 990, 3, 3) == BOARD_KEY_IDLE);
    assert(board_key_sample(&s.key, false, 1015) == BOARD_KEY_SHORT);

    board_key_sync(&s.key, true, 1100); /* Fallback starts with the pin already held. */
    assert(board_key_due_in(&s.key, 1800) == UINT32_MAX);
    assert(board_key_sample(&s.key, false, 2000) == BOARD_KEY_IDLE);
    assert(board_key_sample(&s.key, false, 2025) == BOARD_KEY_IDLE);
}

static void test_power_policy(void)
{
    for (unsigned flags = 0; flags < 16; ++flags) {
        bool valid = (flags & 1) != 0;
        board_power_t p = {.battery = (flags & 2) != 0, .usb = (flags & 4) != 0, .charging = (flags & 8) != 0};
        assert(board_power_saver_active(POWER_SAVE_AUTO, valid, &p) == (valid && p.battery && !p.usb));
        assert(board_power_saver_active(POWER_SAVE_ON, valid, &p));
        assert(!board_power_saver_active(POWER_SAVE_OFF, valid, &p));
    }
    assert(!board_power_saver_active(POWER_SAVE_AUTO, true, NULL));
    assert(board_power_saver_active(POWER_SAVE_ON, false, NULL));
    board_power_t p = {.battery = true, .percent = -1};
    assert(board_park_target(true, 0, true, true, &p) == BOARD_UI_RUNNING);
    assert(board_park_target(true, 1, true, true, &p) == BOARD_UI_RUNNING);
    assert(board_park_target(true, 2, false, true, &p) == BOARD_UI_RUNNING);
    assert(board_park_target(false, 2, true, true, &p) == BOARD_UI_RUNNING);
    assert(board_park_target(true, 2, true, true, &p) == BOARD_PARKED_BATTERY);
    assert(board_park_target(true, 2, true, false, &p) == BOARD_PARKED_UNKNOWN);
    p.usb = true;
    assert(board_park_target(true, 2, true, true, &p) == BOARD_PARKED_USB);
}

int main(void)
{
    test_pose();
    test_touch();
    test_keys();
    test_edge_deadlines();
    test_key_across_sleep();
    test_power_policy();
    puts("Board pose, touch, GPIO edge timing, sleep epochs, and power policy passed");
    return 0;
}
