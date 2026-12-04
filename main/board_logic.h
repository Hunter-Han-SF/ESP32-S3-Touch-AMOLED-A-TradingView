#pragma once

#include <math.h>
#include "board.h"

typedef enum {
    BOARD_UI_RUNNING, BOARD_PARKED_UNKNOWN, BOARD_PARKED_USB, BOARD_PARKED_BATTERY, BOARD_RESUME_PENDING,
} board_park_t;

static inline board_park_t board_park_target(bool saver, uint32_t screen, bool pwr_key,
                                             bool valid, const board_power_t *p)
{
    if (!saver || !screen || (screen & 1) || !pwr_key) return BOARD_UI_RUNNING;
    if (valid && p && p->usb) return BOARD_PARKED_USB;
    if (valid && p && p->battery) return BOARD_PARKED_BATTERY;
    return BOARD_PARKED_UNKNOWN;
}

/* The 05_LVGL_Widgets demo treats +Y as upright and +X as LV_DISP_ROT_270.
 * In the upright case the keys are above the display and USB is below it.
 * Values are clockwise quarter turns of the image relative to that case. */
static inline unsigned board_image_turns(key_edge_t edge)
{
    static const unsigned turns[] = {
        [EDGE_TOP] = 0, [EDGE_LEFT] = 1, [EDGE_RIGHT] = 3, [EDGE_BOTTOM] = 2,
    };
    return turns[edge];
}

/* Input is already in the BSP's upright coordinates (swap XY, mirror Y).
 * Undo only the additional image rotation. The physical panel is square. */
static inline void board_touch_rotate(unsigned turns, int32_t last, int32_t *x, int32_t *y)
{
    int32_t u = *x, v = *y;
    switch (turns) {
    case 1: *x = v;        *y = last - u; break;
    case 2: *x = last - u; *y = last - v; break;
    case 3: *x = last - v; *y = u;        break;
    default: break;
    }
}

typedef struct {
    float x, y, last_x, last_y, last_z;
    uint32_t last_ms, since_ms;
    key_edge_t candidate, confirmed;
    bool sampled, pending, confirmed_valid;
} board_pose_t;

/* Preserve the last delivered edge across flat poses, motion and touch. */
static inline void board_pose_interrupt(board_pose_t *s)
{
    s->sampled = false;
    s->pending = false;
}

static inline bool board_pose_sample(board_pose_t *s, uint32_t now_ms,
                                     float x, float y, float z, key_edge_t *edge)
{
    float norm2 = x * x + y * y + z * z;
    if (!isfinite(norm2) || norm2 < 0.75f * 0.75f || norm2 > 1.25f * 1.25f) {
        board_pose_interrupt(s);
        return false;
    }
    if (s->sampled) {
        float dx = x - s->last_x, dy = y - s->last_y, dz = z - s->last_z;
        if (now_ms - s->last_ms > 100 || dx * dx + dy * dy + dz * dz > 0.35f * 0.35f) {
            board_pose_interrupt(s);
        }
    }
    s->x = s->sampled ? s->x + 0.30f * (x - s->x) : x;
    s->y = s->sampled ? s->y + 0.30f * (y - s->y) : y;
    s->last_x = x;
    s->last_y = y;
    s->last_z = z;
    s->sampled = true;
    s->last_ms = now_ms;

    float ax = fabsf(s->x), ay = fabsf(s->y);
    float planar2 = ax * ax + ay * ay;
    if (planar2 < 0.40f * 0.40f || fabsf(ax - ay) < 0.15f) {
        s->pending = false;
        return false;
    }
    key_edge_t proposed = ax > ay ? (s->x > 0 ? EDGE_LEFT : EDGE_RIGHT)
                                  : (s->y > 0 ? EDGE_TOP : EDGE_BOTTOM);
    if (!s->pending || proposed != s->candidate) {
        s->pending = planar2 >= 0.55f * 0.55f;
        s->candidate = proposed;
        s->since_ms = now_ms;
    }
    if (s->pending && now_ms - s->since_ms >= 600 &&
        (!s->confirmed_valid || proposed != s->confirmed)) {
        s->confirmed = proposed;
        s->confirmed_valid = true;
        *edge = proposed;
        return true;
    }
    return false;
}

enum { BOARD_DEBOUNCE_MS = 25, BOARD_LONG_PRESS_MS = 600 };

/* All scheduled intervals are shorter than half the 32-bit clock period. */
static inline uint32_t board_due_in(uint32_t now, uint32_t deadline)
{
    int32_t remaining = (int32_t)(deadline - now);
    return remaining > 0 ? (uint32_t)remaining : 0;
}

typedef struct {
    uint32_t changed_ms, pressed_ms;
    bool raw, pressed, long_sent;
} board_key_t;

typedef enum { BOARD_KEY_IDLE, BOARD_KEY_SHORT, BOARD_KEY_LONG } board_key_event_t;

static inline board_key_event_t board_key_sample(board_key_t *key, bool down, uint32_t now_ms)
{
    if (down != key->raw) {
        key->raw = down;
        key->changed_ms = now_ms;
    }
    if (key->pressed != down && now_ms - key->changed_ms >= BOARD_DEBOUNCE_MS) {
        key->pressed = down;
        if (!down) {
            if (key->long_sent) return BOARD_KEY_IDLE;
            return key->changed_ms - key->pressed_ms >= BOARD_LONG_PRESS_MS ? BOARD_KEY_LONG : BOARD_KEY_SHORT;
        }
        key->pressed_ms = key->changed_ms;
        key->long_sent = false;
    }
    if (down && key->pressed && !key->long_sent && now_ms - key->pressed_ms >= BOARD_LONG_PRESS_MS) {
        key->long_sent = true;
        return BOARD_KEY_LONG;
    }
    return BOARD_KEY_IDLE;
}

/* An edge can sit in the queue through a busy render. Complete any deadline
 * on the previous level at its captured time before accepting the new level. */
static inline board_key_event_t board_key_edge(board_key_t *key, bool down, uint32_t now_ms)
{
    board_key_event_t previous = board_key_sample(key, key->raw, now_ms);
    board_key_event_t current = board_key_sample(key, down, now_ms);
    return previous != BOARD_KEY_IDLE ? previous : current;
}

static inline uint32_t board_key_due_in(const board_key_t *key, uint32_t now_ms)
{
    if (key->raw != key->pressed) return board_due_in(now_ms, key->changed_ms + BOARD_DEBOUNCE_MS);
    if (key->pressed && !key->long_sent) return board_due_in(now_ms, key->pressed_ms + BOARD_LONG_PRESS_MS);
    return UINT32_MAX;
}

/* A key already down when sampling starts must first debounce a release. */
static inline void board_key_sync(board_key_t *key, bool down, uint32_t now_ms)
{
    *key = (board_key_t){.raw = down, .pressed = down, .long_sent = down,
                         .changed_ms = now_ms, .pressed_ms = now_ms};
}

typedef struct { board_key_t key; uint32_t epoch; } board_key_stream_t;

static inline board_key_event_t board_key_input_edge(board_key_stream_t *s, bool down, uint32_t at_ms,
                                                      uint32_t edge_epoch, uint32_t screen_epoch)
{
    if (!(edge_epoch & 1) || edge_epoch != screen_epoch) return BOARD_KEY_IDLE;
    if (s->epoch != edge_epoch) {
        /* The first rising edge releases a key held across sleep. A falling
         * edge establishes a fresh press in this screen epoch. */
        board_key_sync(&s->key, !down, at_ms);
        s->epoch = edge_epoch;
    }
    return board_key_edge(&s->key, down, at_ms);
}
