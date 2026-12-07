/*
 * split_view - Velvet46 双屏自定义状态屏
 *
 * 中央（右半，CONFIG_ZMK_SPLIT_ROLE_CENTRAL=y）：
 *   - 右屏整块是"终端"：3 行 x 15 字符，内容由电脑通过 raw HID 推过来
 *   - 层 / 修饰键 / WPM / 电量 都从这里产生，并通过 ZMK_SPLIT_RELAY_EVENT 推给左半
 *
 * 外围（左半）：
 *   - 上 2/3：两个电量数字（充电带 +）、层名 + 智能行（修饰键或 WPM）
 *   - 下 1/3：一行动态文字
 *
 * 重要：ZMK 在 peripheral 上不编译 keymap/hid/层事件那套代码
 * （app/CMakeLists.txt 里整块都在 `if ((NOT ZMK_SPLIT) OR ZMK_SPLIT_ROLE_CENTRAL)` 内），
 * 所以本文件里所有 zmk_keymap_* / zmk_hid_* / wpm / layer 事件都只能在中央侧引用。
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(split_view, CONFIG_ZMK_LOG_LEVEL);

#include <zmk/display.h>
#include <zmk/display/status_screen.h>
#include <zmk/event_manager.h>
#include <zmk/battery.h>
#include <zmk/events/battery_state_changed.h>

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
#include <zmk/hid.h>
#include <zmk/keymap.h>
#include <zmk/keys.h>
#include <dt-bindings/zmk/modifiers.h>
#include <zmk/wpm.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/events/modifiers_state_changed.h>
#include <zmk/events/wpm_state_changed.h>
#endif

#if IS_ENABLED(CONFIG_USB_DEVICE_STACK)
#include <zmk/usb.h>
#include <zmk/events/usb_conn_state_changed.h>
#endif

#if IS_ENABLED(CONFIG_ZMK_SPLIT_RELAY_EVENT) && IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
#include <zmk/split/central.h>
#endif

#include "split_view_event.h"

#if IS_ENABLED(CONFIG_RAW_HID)
#include <raw_hid/events.h>
#endif

ZMK_EVENT_IMPL(split_view_state);

/* ---------------- 布局常量（160 x 68） ---------------- */
#define SEP1_Y 25
#define SEP2_Y 45

#define BATT_SELF_X 6
#define BATT_OTHER_X 62
#define LAYER_X 4
#define DYN_X 4

/* 右屏 3 行的 y 坐标（Montserrat 18，行距 22） */
#define LINE_Y0 2
#define LINE_DY 22

/* 左屏多久没收到 relay 就认为链路断了 */
#define LINK_TIMEOUT_MS 10000

/* ---------------- 状态 ---------------- */
static struct split_view_state g_state;
static uint8_t self_batt;
static bool self_charging;

#if !IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
static int64_t last_relay_ms;
#endif

K_MUTEX_DEFINE(sv_lock);

static inline void st_lock(void) { k_mutex_lock(&sv_lock, K_FOREVER); }
static inline void st_unlock(void) { k_mutex_unlock(&sv_lock); }

/* ---------------- LVGL 对象 ---------------- */
static lv_obj_t *scr;

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
static lv_obj_t *l_lines[SV_ROWS];
#else
static lv_obj_t *l_batt_self;
static lv_obj_t *l_batt_other;
static lv_obj_t *l_conn;
static lv_obj_t *l_layer;
static lv_obj_t *l_smart;
static lv_obj_t *l_dyn;
#endif

static void add_separator(lv_obj_t *parent, int y) {
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, 152, 1);
    lv_obj_set_style_bg_color(o, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_align(o, LV_ALIGN_TOP_LEFT, 4, y);
}

static lv_obj_t *add_label(lv_obj_t *parent, const lv_font_t *font, int x, int y) {
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_align(l, LV_ALIGN_TOP_LEFT, x, y);
    lv_label_set_text(l, "");
    return l;
}

/* ---------------- 小工具 ---------------- */
static const char *layer_name(uint8_t idx) {
    /* 和 velvet.keymap 里的层顺序对应，改键位顺序时记得一起改 */
    static const char *names[] = {"BASE", "LOWER", "MOUSE", "TP", "TPSET"};
    if (idx < ARRAY_SIZE(names)) {
        return names[idx];
    }
    return "?";
}

static void mods_text(uint8_t bits, char *out, size_t n) {
    static const struct {
        uint8_t bit;
        const char *name;
    } map[] = {
        {SV_MOD_CTRL, "CTRL"},
        {SV_MOD_SHIFT, "SHIFT"},
        {SV_MOD_ALT, "ALT"},
        {SV_MOD_GUI, "GUI"},
    };

    out[0] = '\0';
    for (size_t i = 0; i < ARRAY_SIZE(map); i++) {
        if (!(bits & map[i].bit)) {
            continue;
        }
        if (out[0] != '\0') {
            strncat(out, "+", n - strlen(out) - 1);
        }
        strncat(out, map[i].name, n - strlen(out) - 1);
    }
}

static void copy_text(char *dst, size_t dstsz, const uint8_t *src, size_t n) {
    n = MIN(n, dstsz - 1);
    for (size_t i = 0; i < n; i++) {
        uint8_t c = src[i];
        dst[i] = (c >= 0x20 && c < 0x7f) ? (char)c : ' ';
    }
    dst[n] = '\0';
    for (int i = (int)n - 1; i >= 0 && dst[i] == ' '; i--) {
        dst[i] = '\0';
    }
}

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
static uint8_t mods_to_bits(zmk_mod_flags_t m) {
    uint8_t out = 0;
    if (m & (MOD_LCTL | MOD_RCTL)) {
        out |= SV_MOD_CTRL;
    }
    if (m & (MOD_LSFT | MOD_RSFT)) {
        out |= SV_MOD_SHIFT;
    }
    if (m & (MOD_LALT | MOD_RALT)) {
        out |= SV_MOD_ALT;
    }
    if (m & (MOD_LGUI | MOD_RGUI)) {
        out |= SV_MOD_GUI;
    }
    return out;
}
#endif

/* ---------------- 渲染 ---------------- */
static void sv_render(void) {
    struct split_view_state st;

    st_lock();
    st = g_state;
    st_unlock();

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    for (int i = 0; i < SV_ROWS; i++) {
        lv_label_set_text(l_lines[i], st.lines[i]);
    }
#else
    char buf[16];

    snprintf(buf, sizeof(buf), "%s%u", self_charging ? "+" : "", self_batt);
    lv_label_set_text(l_batt_self, buf);

    if (st.batt_central > 0) {
        snprintf(buf, sizeof(buf), "%s%u", st.charging_central ? "+" : "", st.batt_central);
        lv_label_set_text(l_batt_other, buf);
    } else {
        lv_label_set_text(l_batt_other, "--");
    }

    bool linked = (k_uptime_get() - last_relay_ms) < LINK_TIMEOUT_MS;
    lv_label_set_text(l_conn, linked ? "LINK" : "--");

    lv_label_set_text(l_layer, layer_name(st.layer));

    char m[24];
    mods_text(st.mods, m, sizeof(m));
    if (m[0] != '\0') {
        lv_label_set_text(l_smart, m);
    } else {
        snprintf(buf, sizeof(buf), "%u WPM", st.wpm);
        lv_label_set_text(l_smart, buf);
    }

    lv_label_set_text(l_dyn, st.short_line);
#endif
}

static void sv_work_cb(struct k_work *work) { sv_render(); }
K_WORK_DEFINE(sv_work, sv_work_cb);

static void sv_schedule(void) {
    if (zmk_display_is_initialized()) {
        k_work_submit_to_queue(zmk_display_work_q(), &sv_work);
    }
}

/* ---------------- 中央：把状态推给左半 ---------------- */
#if IS_ENABLED(CONFIG_ZMK_SPLIT_RELAY_EVENT) && IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
ZMK_RELAY_EVENT_CENTRAL_TO_PERIPHERAL(split_view_state, sv, )

static void sv_relay_cb(struct k_work *work) {
    struct split_view_state st;
    struct k_work_delayable *dwork = CONTAINER_OF(work, struct k_work_delayable, work);

    st_lock();
    st = g_state;
    st_unlock();

    raise_split_view_state(st);

    /* 心跳：没新内容也每 3 秒同步一次，左半靠它判断链路 */
    k_work_reschedule(dwork, K_SECONDS(3));
}

K_WORK_DELAYABLE_DEFINE(sv_relay, sv_relay_cb);

static void sv_relay_soon(void) { k_work_reschedule(&sv_relay, K_MSEC(120)); }
static void sv_relay_start(void) { k_work_reschedule(&sv_relay, K_NO_WAIT); }
#endif

/* ---------------- 外围：接收 relay ---------------- */
#if IS_ENABLED(CONFIG_ZMK_SPLIT_RELAY_EVENT) && !IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
ZMK_RELAY_EVENT_HANDLE(split_view_state, sv, )

static int sv_relay_in_cb(const zmk_event_t *eh) {
    const struct split_view_state *ev = as_split_view_state(eh);

    if (ev == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    st_lock();
    g_state = *ev;
    last_relay_ms = k_uptime_get();
    st_unlock();

    sv_schedule();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(sv_relay_in, sv_relay_in_cb);
ZMK_SUBSCRIPTION(sv_relay_in, split_view_state);
#endif

/* ---------------- 电脑推过来的文本（raw HID，只有中央有） ---------------- */
#if IS_ENABLED(CONFIG_RAW_HID)
static void sv_apply_hid(const uint8_t *d, uint8_t len) {
    uint8_t cmd = d[0];

    st_lock();
    switch (cmd) {
    case 0x01: /* 整屏：3 行 x 15 字符 */
        for (int r = 0; r < SV_ROWS; r++) {
            size_t off = 1 + (size_t)r * SV_COLS;
            if (off < len) {
                copy_text(g_state.lines[r], SV_COLS + 1, d + off,
                          MIN((size_t)(len - off), (size_t)SV_COLS));
            } else {
                g_state.lines[r][0] = '\0';
            }
        }
        break;
    case 0x02: { /* 单行：(cmd, row, 15 字节) */
        if (len < 3) {
            break;
        }
        uint8_t row = d[1];
        if (row >= SV_ROWS) {
            break;
        }
        copy_text(g_state.lines[row], SV_COLS + 1, d + 2,
                  MIN((size_t)(len - 2), (size_t)SV_COLS));
        break;
    }
    case 0x03: /* 左半底部那一行 */
        copy_text(g_state.short_line, SV_SHORT + 1, d + 1,
                  MIN((size_t)(len - 1), (size_t)SV_SHORT));
        break;
    default:
        break;
    }
    st_unlock();
}

static int sv_raw_hid_cb(const zmk_event_t *eh) {
    struct raw_hid_received_event *ev = as_raw_hid_received_event(eh);

    if (ev == NULL || ev->data == NULL || ev->length < 2) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    sv_apply_hid(ev->data, ev->length);
    sv_schedule();
#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL) && IS_ENABLED(CONFIG_ZMK_SPLIT_RELAY_EVENT)
    sv_relay_soon();
#endif
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(sv_raw_hid, sv_raw_hid_cb);
ZMK_SUBSCRIPTION(sv_raw_hid, raw_hid_received_event);
#endif /* CONFIG_RAW_HID */

/* ---------------- 电量（两边都有） ---------------- */
static int sv_battery_cb(const zmk_event_t *eh) {
    const struct zmk_battery_state_changed *ev = as_zmk_battery_state_changed(eh);

    self_batt = (ev != NULL) ? ev->state_of_charge : zmk_battery_state_of_charge();

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    st_lock();
    g_state.batt_central = self_batt;
    st_unlock();
#endif

    sv_schedule();
#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL) && IS_ENABLED(CONFIG_ZMK_SPLIT_RELAY_EVENT)
    sv_relay_soon();
#endif
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(sv_battery, sv_battery_cb);
ZMK_SUBSCRIPTION(sv_battery, zmk_battery_state_changed);

/* ---------------- 中央专有：层 / 修饰键 / WPM / USB ---------------- */
#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)

static int sv_layer_cb(const zmk_event_t *eh) {
    st_lock();
    g_state.layer = (uint8_t)zmk_keymap_highest_layer_active();
    st_unlock();

    sv_schedule();
#if IS_ENABLED(CONFIG_ZMK_SPLIT_RELAY_EVENT)
    sv_relay_soon();
#endif
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(sv_layer, sv_layer_cb);
ZMK_SUBSCRIPTION(sv_layer, zmk_layer_state_changed);

static int sv_mods_cb(const zmk_event_t *eh) {
    st_lock();
    g_state.mods = mods_to_bits(zmk_hid_get_explicit_mods());
    st_unlock();

    sv_schedule();
#if IS_ENABLED(CONFIG_ZMK_SPLIT_RELAY_EVENT)
    sv_relay_soon();
#endif
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(sv_mods, sv_mods_cb);
ZMK_SUBSCRIPTION(sv_mods, zmk_modifiers_state_changed);

static int sv_wpm_cb(const zmk_event_t *eh) {
    const struct zmk_wpm_state_changed *ev = as_zmk_wpm_state_changed(eh);
    int wpm = (ev != NULL) ? ev->state : zmk_wpm_get_state();

    st_lock();
    g_state.wpm = (uint8_t)MIN(MAX(wpm, 0), 255);
    st_unlock();

    sv_schedule();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(sv_wpm, sv_wpm_cb);
ZMK_SUBSCRIPTION(sv_wpm, zmk_wpm_state_changed);

#endif /* CONFIG_ZMK_SPLIT_ROLE_CENTRAL */

#if IS_ENABLED(CONFIG_USB_DEVICE_STACK) && IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
static int sv_usb_cb(const zmk_event_t *eh) {
    self_charging = zmk_usb_is_powered();

    st_lock();
    g_state.charging_central = self_charging;
    st_unlock();

    sv_schedule();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(sv_usb, sv_usb_cb);
ZMK_SUBSCRIPTION(sv_usb, zmk_usb_conn_state_changed);
#endif

/* ---------------- 初始化 ---------------- */
static void sv_build_ui(lv_obj_t *parent) {
#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    for (int i = 0; i < SV_ROWS; i++) {
        l_lines[i] = add_label(parent, &lv_font_montserrat_18, 4, LINE_Y0 + i * LINE_DY);
    }
#else
    l_batt_self = add_label(parent, &lv_font_montserrat_22, BATT_SELF_X, 1);
    l_batt_other = add_label(parent, &lv_font_montserrat_22, BATT_OTHER_X, 1);

    l_conn = add_label(parent, &lv_font_montserrat_10, 0, 8);
    lv_obj_align(l_conn, LV_ALIGN_TOP_RIGHT, -4, 8);

    add_separator(parent, SEP1_Y);

    l_layer = add_label(parent, &lv_font_montserrat_18, LAYER_X, 27);

    l_smart = add_label(parent, &lv_font_montserrat_10, 0, 32);
    lv_obj_align(l_smart, LV_ALIGN_TOP_RIGHT, -4, 32);

    add_separator(parent, SEP2_Y);

    l_dyn = add_label(parent, &lv_font_montserrat_14, DYN_X, 48);
#endif
}

lv_obj_t *zmk_display_status_screen() {
    scr = lv_obj_create(NULL);
    sv_build_ui(scr);

    self_batt = zmk_battery_state_of_charge();

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    st_lock();
    g_state.batt_central = self_batt;
    g_state.layer = (uint8_t)zmk_keymap_highest_layer_active();
    strcpy(g_state.lines[0], "waiting");
    strcpy(g_state.lines[1], "for");
    strcpy(g_state.lines[2], "host...");
    g_state.short_line[0] = '\0';
    st_unlock();
#else
    last_relay_ms = 0;
#endif

    sv_render();

#if IS_ENABLED(CONFIG_ZMK_SPLIT_RELAY_EVENT) && IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    sv_relay_start();
#endif

    return scr;
}
