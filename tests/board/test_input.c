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

int main(void)
{
    test_pose();
    test_touch();
    test_keys();
    puts("Board pose, touch coordinates, and key timing passed");
    return 0;
}
