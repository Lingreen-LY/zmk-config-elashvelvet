/*
 * split_view - Velvet46 双屏
 *
 * 分工（按数据在哪一边决定）：
 *   central（右半）  = 状态屏：L/R 电量、host 连接方式、层号、修饰键、split 链路
 *   peripheral（左半）= 3 行终端：只显示电脑推来的文字
 *
 * 数据流：
 *   host --raw HID--> central --relay(svt)--> peripheral 3 行
 *   peripheral --relay(svp：充电位 + 2s 心跳)--> central
 *
 * 为什么反过来：
 *   layer/mods/endpoint/自己的电量/raw HID 全在 central，本地画零延迟；
 *   peripheral 没有 keymap/hid/endpoint，唯一要显示的就是 host 文字，
 *   relay 一次就够，不需要再为“显示对面的状态”维护心跳/超时/轮询。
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

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/sensor.h>
#include <zmk/battery.h>
#include <zmk/events/battery_state_changed.h>
#include <zmk/endpoints.h>
#include <zmk/events/endpoint_changed.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/events/modifiers_state_changed.h>
#include <zmk/hid.h>
#include <zmk/keymap.h>
#include <zmk/keys.h>
#include <zmk/usb.h>
#include <dt-bindings/zmk/modifiers.h>
#endif

#if defined(CONFIG_SOC_SERIES_NRF52X)
#include <hal/nrf_power.h>
#endif

#if IS_ENABLED(CONFIG_ZMK_SPLIT_RELAY_EVENT) && IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
#include <zmk/split/central.h>
#endif

#if IS_ENABLED(CONFIG_RAW_HID) && IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
#include <raw_hid/events.h>
#endif

#include "split_view_event.h"

ZMK_EVENT_IMPL(split_view_text);
ZMK_EVENT_IMPL(split_view_periph);

/* ---------------- relay 宏（方向按角色） ---------------- */
#if IS_ENABLED(CONFIG_ZMK_SPLIT_RELAY_EVENT)
#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
/* 文字：central -> peripheral */
ZMK_RELAY_EVENT_CENTRAL_TO_PERIPHERAL(split_view_text, svt, )
/* 充电位 + 心跳：peripheral -> central */
ZMK_RELAY_EVENT_HANDLE(split_view_periph, svp, )
#else
ZMK_RELAY_EVENT_HANDLE(split_view_text, svt, )
ZMK_RELAY_EVENT_PERIPHERAL_TO_CENTRAL(split_view_periph, svp, )
#endif
#endif /* CONFIG_ZMK_SPLIT_RELAY_EVENT */

/* ---------------- 布局常量（160 x 68） ---------------- */
#define SEP1_Y 25
#define SEP2_Y 45

/* 状态屏上两个电量：L = 左半(peripheral)，R = 右半(central 自己) */
#define TAG_L_X 0
#define BATT_L_X 10
#define TAG_R_X 64
#define BATT_R_X 74

#define LAYER_X 4
#define DYN_X 4

/* 3 行终端的 y 坐标（Montserrat 18，行距 22） */
#define LINE_Y0 2
#define LINE_DY 22

/* 多久没收到 peripheral 的心跳就认为它掉了 */
#define LINK_TIMEOUT_MS 10000
/* 兜底轮询周期：central 用来刷新链路/充电，peripheral 用来发心跳 */
#define POLL_PERIOD_MS 2000

K_MUTEX_DEFINE(sv_lock);

static inline void st_lock(void) { k_mutex_lock(&sv_lock, K_FOREVER); }
static inline void st_unlock(void) { k_mutex_unlock(&sv_lock); }

/* ---------------- 小工具 ---------------- */

/*
 * 只有文本真的变了才碰 LVGL。
 * lv_label_set_text() 内部第一件事就是 lv_obj_invalidate()，不做比较。
 */
static void label_set(lv_obj_t *l, const char *s) {
    const char *cur = lv_label_get_text(l);

    if (cur == NULL || strcmp(cur, s) != 0) {
        lv_label_set_text(l, s);
    }
}

/* VBUS 检测位：不需要 USB 协议栈，两边都能读 */
static bool sv_vbus_present(void) {
#if defined(CONFIG_SOC_SERIES_NRF52X)
    return nrf_power_usbregstatus_vbusdet_get(NRF_POWER);
#else
    return false;
#endif
}

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
static bool sv_usb_powered(void) {
#if IS_ENABLED(CONFIG_ZMK_USB)
    return zmk_usb_is_powered();
#else
    return false;
#endif
}
#endif

static bool sv_charging_now(void) {
#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    /* 寄存器先读，USB 栈兜底；两个都失效才认为没插电 */
    return sv_vbus_present() || sv_usb_powered();
#else
    return sv_vbus_present();
#endif
}

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
/*
 * 直接读一次电池传感器。
 * 为什么需要：battery.c 只在“值变了”时发事件；右半插着 USB 刷机时
 * 充电采样被我们丢掉，拔线后如果值没变（比如满电 100）就永远等不到事件，
 * R 会一直显示 --。拔线时主动读一次，拿到拔线后的真实 VDDH。
 */
#if DT_HAS_CHOSEN(zmk_battery)
static const struct device *const sv_batt_dev = DEVICE_DT_GET(DT_CHOSEN(zmk_battery));

static bool sv_read_self_batt(uint8_t *out) {
    struct sensor_value v;

    if (!device_is_ready(sv_batt_dev)) {
        return false;
    }
    if (sensor_sample_fetch(sv_batt_dev) != 0) {
        return false;
    }
    if (sensor_channel_get(sv_batt_dev, SENSOR_CHAN_GAUGE_STATE_OF_CHARGE, &v) != 0) {
        return false;
    }
    if (v.val1 < 0) {
        return false;
    }

    *out = (uint8_t)MIN(v.val1, 100);
    return true;
}
#else
static bool sv_read_self_batt(uint8_t *out) { return false; }
#endif
#endif /* CONFIG_ZMK_SPLIT_ROLE_CENTRAL */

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

/* ---------------- 状态（两边各一份，按角色编译） ---------------- */
#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)

struct central_state {
    uint8_t layer;
    uint8_t mods;
    uint8_t self_batt;
    bool have_self_batt;
    bool self_charging;
    uint8_t periph_batt;
    bool periph_batt_valid;
    bool periph_charging;
    int64_t last_periph_ms;
    char conn[8];
    char lines[SV_ROWS][SV_COLS + 1];
    char short_line[SV_SHORT + 1];
};

static struct central_state g;

static lv_obj_t *l_tag_l;
static lv_obj_t *l_tag_r;
static lv_obj_t *l_batt_l;
static lv_obj_t *l_batt_r;
static lv_obj_t *l_conn;
static lv_obj_t *l_layer;
static lv_obj_t *l_smart;
static lv_obj_t *l_dyn;

#else /* peripheral */

static char p_lines[SV_ROWS][SV_COLS + 1];
static lv_obj_t *l_lines[SV_ROWS];

#endif

/* ---------------- 修饰键文字（central） ---------------- */
#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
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

/* host 连接方式：USB / BT0..BT4 / -- */
static void sv_update_conn(void) {
    struct zmk_endpoint_instance ep = zmk_endpoint_get_selected();
    char tmp[sizeof(g.conn)];

    switch (ep.transport) {
    case ZMK_TRANSPORT_USB:
        strcpy(tmp, "USB");
        break;
    case ZMK_TRANSPORT_BLE:
        snprintf(tmp, sizeof(tmp), "BT%d", ep.ble.profile_index);
        break;
    default:
        strcpy(tmp, "--");
        break;
    }

    st_lock();
    memcpy(g.conn, tmp, sizeof(tmp));
    st_unlock();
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
#endif /* CONFIG_ZMK_SPLIT_ROLE_CENTRAL */

/* ---------------- 渲染 ---------------- */
#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)

static void sv_render(void) {
    struct central_state c;
    char buf[16];

    st_lock();
    c = g;
    st_unlock();

    bool online = c.last_periph_ms != 0 &&
                  (k_uptime_get() - c.last_periph_ms) < LINK_TIMEOUT_MS;

    if (!online) {
        strcpy(buf, "--");
    } else if (c.periph_charging) {
        strcpy(buf, "CHG");
    } else if (c.periph_batt_valid) {
        snprintf(buf, sizeof(buf), "%u", c.periph_batt);
    } else {
        strcpy(buf, "--");
    }
    label_set(l_batt_l, buf);

    if (c.self_charging) {
        strcpy(buf, "CHG");
    } else if (c.have_self_batt) {
        snprintf(buf, sizeof(buf), "%u", c.self_batt);
    } else {
        strcpy(buf, "--");
    }
    label_set(l_batt_r, buf);

    label_set(l_conn, c.conn[0] != '\0' ? c.conn : "--");

    snprintf(buf, sizeof(buf), "L%u", c.layer);
    label_set(l_layer, buf);

    char m[24];
    mods_text(c.mods, m, sizeof(m));
    label_set(l_smart, m);

    label_set(l_dyn, online ? c.short_line : "NO LINK");
}

#else /* peripheral */

static void sv_render(void) {
    char lines[SV_ROWS][SV_COLS + 1];

    st_lock();
    memcpy(lines, p_lines, sizeof(lines));
    st_unlock();

    for (int i = 0; i < SV_ROWS; i++) {
        label_set(l_lines[i], lines[i]);
    }
}

#endif /* CONFIG_ZMK_SPLIT_ROLE_CENTRAL */

static void sv_work_cb(struct k_work *work) { sv_render(); }
K_WORK_DEFINE(sv_work, sv_work_cb);

static void sv_schedule(void) {
    if (zmk_display_is_initialized()) {
        k_work_submit_to_queue(zmk_display_work_q(), &sv_work);
    }
}

/* ================================================================== */
/* 中央（右半）：状态屏 + 收 host 文字并转发给左半                      */
/* ================================================================== */
#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)

/* 文字 relay：120ms 去抖，一次把 3 行发过去 */
static void sv_text_relay_cb(struct k_work *work) {
    struct split_view_text ev;

    st_lock();
    memcpy(ev.lines, g.lines, sizeof(ev.lines));
    st_unlock();

    raise_split_view_text(ev);
}
K_WORK_DELAYABLE_DEFINE(sv_text_relay, sv_text_relay_cb);

/* --- 自己的电量 / USB --- */
static int sv_self_batt_cb(const zmk_event_t *eh) {
    const struct zmk_battery_state_changed *ev = as_zmk_battery_state_changed(eh);
    uint8_t soc = (ev != NULL) ? ev->state_of_charge : zmk_battery_state_of_charge();

    /* 插着 USB 时 VDDH 被顶到 ~4.7V，百分比是假的（永远 100） */
    if (sv_charging_now()) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    st_lock();
    g.self_batt = soc;
    g.have_self_batt = true;
    st_unlock();

    sv_schedule();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(sv_self_batt, sv_self_batt_cb);
ZMK_SUBSCRIPTION(sv_self_batt, zmk_battery_state_changed);

/* --- 左半的电量（central 通过 BAS 拿） --- */
static int sv_periph_batt_cb(const zmk_event_t *eh) {
    const struct zmk_peripheral_battery_state_changed *ev =
        as_zmk_peripheral_battery_state_changed(eh);

    if (ev == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    st_lock();
    if (ev->state_of_charge == 0) {
        g.periph_batt_valid = false;
        /* BAS 断开事件：立刻按离线处理，不用等心跳超时 */
        g.last_periph_ms = 0;
    } else if (!g.periph_charging) {
        /* 左半充电时 BAS 也是假 100，丢掉，等它拔线后的新采样 */
        g.periph_batt = ev->state_of_charge;
        g.periph_batt_valid = true;
    }
    st_unlock();

    sv_schedule();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(sv_periph_batt, sv_periph_batt_cb);
ZMK_SUBSCRIPTION(sv_periph_batt, zmk_peripheral_battery_state_changed);

/* --- 左半的充电位 + 心跳 --- */
static int sv_periph_cb(const zmk_event_t *eh) {
    const struct split_view_periph *ev = as_split_view_periph(eh);
    bool was_online;

    if (ev == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    st_lock();
    was_online = (g.last_periph_ms != 0) &&
                 (k_uptime_get() - g.last_periph_ms) < LINK_TIMEOUT_MS;
    g.last_periph_ms = k_uptime_get();
    g.periph_charging = ev->charging;
    if (!was_online && ev->charging) {
        /* 刚上线就在充电：之前 BAS 拿到的 100 是假值，丢掉 */
        g.periph_batt_valid = false;
    }
    st_unlock();

    /* 左半刚连上（或重连）：把当前 3 行补发一次，免得它停在 waiting */
    if (!was_online) {
        k_work_reschedule(&sv_text_relay, K_NO_WAIT);
    }

    sv_schedule();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(sv_periph, sv_periph_cb);
ZMK_SUBSCRIPTION(sv_periph, split_view_periph);

/* --- 层 / 修饰键 / host 连接方式（全部本地） --- */
static int sv_layer_cb(const zmk_event_t *eh) {
    st_lock();
    g.layer = (uint8_t)zmk_keymap_highest_layer_active();
    st_unlock();

    sv_schedule();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(sv_layer, sv_layer_cb);
ZMK_SUBSCRIPTION(sv_layer, zmk_layer_state_changed);

static int sv_mods_cb(const zmk_event_t *eh) {
    st_lock();
    g.mods = mods_to_bits(zmk_hid_get_explicit_mods());
    st_unlock();

    sv_schedule();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(sv_mods, sv_mods_cb);
ZMK_SUBSCRIPTION(sv_mods, zmk_modifiers_state_changed);

static int sv_endpoint_cb(const zmk_event_t *eh) {
    sv_update_conn();
    sv_schedule();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(sv_endpoint, sv_endpoint_cb);
ZMK_SUBSCRIPTION(sv_endpoint, zmk_endpoint_changed);

/* --- 电脑推来的文本 --- */
#if IS_ENABLED(CONFIG_RAW_HID)
static int sv_raw_hid_cb(const zmk_event_t *eh) {
    struct raw_hid_received_event *ev = as_raw_hid_received_event(eh);
    uint8_t cmd;

    if (ev == NULL || ev->data == NULL || ev->length < 2) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    cmd = ev->data[0];

    st_lock();
    switch (cmd) {
    case 0x01: /* 整屏：3 行 x 15 字符 */
        for (int r = 0; r < SV_ROWS; r++) {
            size_t off = 1 + (size_t)r * SV_COLS;
            if (off < ev->length) {
                copy_text(g.lines[r], SV_COLS + 1, ev->data + off,
                          MIN((size_t)(ev->length - off), (size_t)SV_COLS));
            } else {
                g.lines[r][0] = '\0';
            }
        }
        break;
    case 0x02: { /* 单行：(cmd, row, 15 字节) */
        if (ev->length < 3) {
            break;
        }
        uint8_t row = ev->data[1];
        if (row >= SV_ROWS) {
            break;
        }
        copy_text(g.lines[row], SV_COLS + 1, ev->data + 2,
                  MIN((size_t)(ev->length - 2), (size_t)SV_COLS));
        break;
    }
    case 0x03: /* 状态屏底部那一行（不转发，central 自己显示） */
        copy_text(g.short_line, SV_SHORT + 1, ev->data + 1,
                  MIN((size_t)(ev->length - 1), (size_t)SV_SHORT));
        break;
    default:
        break;
    }
    st_unlock();

    if (cmd == 0x01 || cmd == 0x02) {
        k_work_reschedule(&sv_text_relay, K_MSEC(120));
    } else if (cmd == 0x03) {
        sv_schedule();
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(sv_raw_hid, sv_raw_hid_cb);
ZMK_SUBSCRIPTION(sv_raw_hid, raw_hid_received_event);
#endif /* CONFIG_RAW_HID */

/* --- 2s 兜底：USB 插拔 + 左半心跳超时（超时后要重画成 NO LINK） --- */
static void sv_poll_cb(struct k_work *work) {
    struct k_work_delayable *dwork = CONTAINER_OF(work, struct k_work_delayable, work);
    bool chg = sv_charging_now();
    bool need_read;
    bool was_charging;

    st_lock();
    was_charging = g.self_charging;
    g.self_charging = chg;
    /* 刚拔线，或者一直没拿到有效电量：直接读一次传感器 */
    need_read = !chg && (was_charging || !g.have_self_batt);
    st_unlock();

    if (need_read) {
        uint8_t soc;
        if (sv_read_self_batt(&soc)) {
            st_lock();
            g.self_batt = soc;
            g.have_self_batt = true;
            st_unlock();
        }
    }

    sv_schedule();
    k_work_reschedule(dwork, K_MSEC(POLL_PERIOD_MS));
}

K_WORK_DELAYABLE_DEFINE(sv_poll, sv_poll_cb);

/* --- UI --- */
static void sv_build_ui(lv_obj_t *parent) {
    l_tag_l = add_label(parent, &lv_font_montserrat_10, TAG_L_X, 12);
    lv_label_set_text(l_tag_l, "L");

    l_batt_l = add_label(parent, &lv_font_montserrat_18, BATT_L_X, 1);

    l_tag_r = add_label(parent, &lv_font_montserrat_10, TAG_R_X, 12);
    lv_label_set_text(l_tag_r, "R");

    l_batt_r = add_label(parent, &lv_font_montserrat_18, BATT_R_X, 1);

    l_conn = add_label(parent, &lv_font_montserrat_10, 0, 8);
    lv_obj_align(l_conn, LV_ALIGN_TOP_RIGHT, -4, 8);

    add_separator(parent, SEP1_Y);

    l_layer = add_label(parent, &lv_font_montserrat_18, LAYER_X, 27);

    l_smart = add_label(parent, &lv_font_montserrat_10, 0, 32);
    lv_obj_align(l_smart, LV_ALIGN_TOP_RIGHT, -4, 32);

    add_separator(parent, SEP2_Y);

    l_dyn = add_label(parent, &lv_font_montserrat_14, DYN_X, 48);
}

lv_obj_t *zmk_display_status_screen() {
    lv_obj_t *scr = lv_obj_create(NULL);
    sv_build_ui(scr);

    uint8_t init_soc = zmk_battery_state_of_charge();
    bool init_chg = sv_charging_now();

    if (!init_chg && init_soc == 0) {
        uint8_t soc;
        if (sv_read_self_batt(&soc)) {
            init_soc = soc;
        }
    }

    st_lock();
    g.self_batt = init_soc;
    g.self_charging = init_chg;
    g.have_self_batt = !init_chg && (init_soc > 0);
    g.layer = (uint8_t)zmk_keymap_highest_layer_active();
    if (g.lines[0][0] == '\0') {
        strcpy(g.lines[0], "waiting");
        strcpy(g.lines[1], "for");
        strcpy(g.lines[2], "host...");
    }
    g.short_line[0] = '\0';
    st_unlock();

    sv_update_conn();
    sv_render();

    k_work_reschedule(&sv_poll, K_MSEC(500));

    return scr;
}

/* ================================================================== */
/* 外围（左半）：3 行终端 + 发充电位/心跳                              */
/* ================================================================== */
#else

static int sv_text_cb(const zmk_event_t *eh) {
    const struct split_view_text *ev = as_split_view_text(eh);

    if (ev == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    st_lock();
    memcpy(p_lines, ev->lines, sizeof(p_lines));
    st_unlock();

    sv_schedule();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(sv_text, sv_text_cb);
ZMK_SUBSCRIPTION(sv_text, split_view_text);

/* 2s 一次：充电位 + 心跳；左半没有别的状态要发 */
static void sv_poll_cb(struct k_work *work) {
    struct k_work_delayable *dwork = CONTAINER_OF(work, struct k_work_delayable, work);
    struct split_view_periph ev = {.charging = sv_charging_now()};

    raise_split_view_periph(ev);

    k_work_reschedule(dwork, K_MSEC(POLL_PERIOD_MS));
}

K_WORK_DELAYABLE_DEFINE(sv_poll, sv_poll_cb);

static void sv_build_ui(lv_obj_t *parent) {
    for (int i = 0; i < SV_ROWS; i++) {
        l_lines[i] = add_label(parent, &lv_font_montserrat_18, 4, LINE_Y0 + i * LINE_DY);
    }
}

lv_obj_t *zmk_display_status_screen() {
    lv_obj_t *scr = lv_obj_create(NULL);
    sv_build_ui(scr);

    st_lock();
    if (p_lines[0][0] == '\0') {
        strcpy(p_lines[0], "waiting");
        strcpy(p_lines[1], "for");
        strcpy(p_lines[2], "host...");
    }
    st_unlock();

    sv_render();

    k_work_reschedule(&sv_poll, K_MSEC(500));

    return scr;
}

#endif /* CONFIG_ZMK_SPLIT_ROLE_CENTRAL */
