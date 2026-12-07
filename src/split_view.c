/*
 * split_view - Velvet46 双屏自定义状态屏
 *
 * 中央（右半，CONFIG_ZMK_SPLIT_ROLE_CENTRAL=y）：
 *   - 右屏整块是"终端"：3 行 x 15 字符，内容由电脑通过 raw HID 推过来
 *   - 层 / 修饰键 / 电量 / host 连接方式 都从这里产生，并通过
 *     ZMK_SPLIT_RELAY_EVENT 推给左半
 *
 * 外围（左半）：
 *   - 上 2/3：两个电量（L/R 标记，充电时显示 CHG）、host 连接方式、
 *     层号 + 修饰键（链路断了改成 NO LINK）
 *   - 下 1/3：一行动态文字
 *
 * 刷新策略：
 *   - 所有 label 只在文本真正变化时才 set_text —— LVGL 的 set_text 会无条件
 *     invalidate，哪怕字符串一模一样，所以“没变也重画”必须在调用侧挡掉。
 *   - 左屏用 2s 轮询兜底：链路超时、插拔 USB 都能自己翻过来，不依赖事件。
 *
 * 重要：ZMK 在 peripheral 上不编译 keymap/hid/层事件那套代码
 * （app/CMakeLists.txt 里整块都在 `if ((NOT ZMK_SPLIT) OR ZMK_SPLIT_ROLE_CENTRAL)` 内），
 * 所以本文件里所有 zmk_keymap_* / zmk_hid_* / endpoint / layer 事件都只能在中央侧引用。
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
#include <zmk/endpoints.h>
#include <zmk/events/endpoint_changed.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/events/modifiers_state_changed.h>
#endif

#if defined(CONFIG_SOC_SERIES_NRF52X)
#include <hal/nrf_power.h>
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

/* 电量左边的小 L/R 标记，以及数字本身的 x */
#define TAG_SELF_X 0
#define BATT_SELF_X 10
#define TAG_OTHER_X 64
#define BATT_OTHER_X 74

#define LAYER_X 4
#define DYN_X 4

/* 右屏 3 行的 y 坐标（Montserrat 18，行距 22） */
#define LINE_Y0 2
#define LINE_DY 22

/* 左屏多久没收到 relay 就认为链路断了 */
#define LINK_TIMEOUT_MS 10000
/* 左屏兜底轮询：链路超时、USB 插拔都靠它 */
#define POLL_PERIOD_MS 2000

/* ---------------- 状态 ---------------- */
static struct split_view_state g_state;
static uint8_t self_batt;
static bool have_self_batt;
static bool self_charging;

#if !IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
static int64_t last_relay_ms;
static bool have_relay;
#endif

K_MUTEX_DEFINE(sv_lock);

static inline void st_lock(void) { k_mutex_lock(&sv_lock, K_FOREVER); }
static inline void st_unlock(void) { k_mutex_unlock(&sv_lock); }

/* ---------------- 小工具 ---------------- */

/*
 * 只有文本真的变了才碰 LVGL。
 * lv_label_set_text() 内部第一件事就是 lv_obj_invalidate()，不做比较；
 * 这里先比一次，心跳/重复文本就不会把整屏标脏。
 */
static void label_set(lv_obj_t *l, const char *s) {
    const char *cur = lv_label_get_text(l);

    if (cur == NULL || strcmp(cur, s) != 0) {
        lv_label_set_text(l, s);
    }
}

/*
 * 有没有 USB 供电。
 * 这里直接读 nRF 的 VBUS 检测位，不需要 USB 协议栈 —— peripheral 上也能用。
 * （nice_nano 的电池电压量的是 VDDH，插 USB 时会被顶到 ~4.7V，百分比会假 100，
 *   所以左半必须知道“现在插着电”，否则只能显示那个假数字。）
 */
static bool sv_vbus_present(void) {
#if defined(CONFIG_SOC_SERIES_NRF52X)
    return nrf_power_usbregstatus_vbusdet_get(NRF_POWER);
#else
    return false;
#endif
}

/* ---------------- LVGL 对象 ---------------- */
static lv_obj_t *scr;

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
static lv_obj_t *l_lines[SV_ROWS];
#else
static lv_obj_t *l_tag_self;
static lv_obj_t *l_tag_other;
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

/* ---------------- 修饰键文字 ---------------- */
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

/* 当前 host 连接方式：USB / BT0..BT4 / --（没连主机） */
static void sv_update_conn(void) {
    struct zmk_endpoint_instance ep = zmk_endpoint_get_selected();
    char tmp[sizeof(g_state.conn)];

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
    memcpy(g_state.conn, tmp, sizeof(tmp));
    st_unlock();
}
#endif /* CONFIG_ZMK_SPLIT_ROLE_CENTRAL */

/* ---------------- 渲染 ---------------- */
static void sv_render(void) {
    struct split_view_state st;

    st_lock();
    st = g_state;
    st_unlock();

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    for (int i = 0; i < SV_ROWS; i++) {
        label_set(l_lines[i], st.lines[i]);
    }
#else
    char buf[16];

    if (self_charging) {
        strcpy(buf, "CHG");
    } else if (have_self_batt) {
        snprintf(buf, sizeof(buf), "%u", self_batt);
    } else {
        strcpy(buf, "--");
    }
    label_set(l_batt_self, buf);

    if (st.charging_central) {
        label_set(l_batt_other, "CHG");
    } else if (st.batt_valid) {
        snprintf(buf, sizeof(buf), "%u", st.batt_central);
        label_set(l_batt_other, buf);
    } else {
        label_set(l_batt_other, "--");
    }

    label_set(l_conn, st.conn[0] != '\0' ? st.conn : "--");

    snprintf(buf, sizeof(buf), "L%u", st.layer);
    label_set(l_layer, buf);

    char m[24];
    mods_text(st.mods, m, sizeof(m));

    bool linked = have_relay && (k_uptime_get() - last_relay_ms) < LINK_TIMEOUT_MS;
    label_set(l_smart, (have_relay && !linked) ? "NO LINK" : m);

    label_set(l_dyn, st.short_line);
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
    have_relay = true;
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
    uint8_t soc = (ev != NULL) ? ev->state_of_charge : zmk_battery_state_of_charge();

    /*
     * 插着 USB 时 VDDH 被顶到 ~4.7V，这个百分比是假的（永远是 100）。
     * 所以充电期间的采样直接丢掉，保留充电前的最后一个可信值；
     * 充电状态本身用 CHG 表示。
     */
    if (sv_vbus_present()) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    self_batt = soc;
    have_self_batt = true;

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    st_lock();
    g_state.batt_central = self_batt;
    g_state.batt_valid = 1;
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

/* ---------------- 中央专有：层 / 修饰键 / host 连接方式 ---------------- */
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

static int sv_endpoint_cb(const zmk_event_t *eh) {
    sv_update_conn();
    sv_schedule();
#if IS_ENABLED(CONFIG_ZMK_SPLIT_RELAY_EVENT)
    sv_relay_soon();
#endif
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(sv_endpoint, sv_endpoint_cb);
ZMK_SUBSCRIPTION(sv_endpoint, zmk_endpoint_changed);

#endif /* CONFIG_ZMK_SPLIT_ROLE_CENTRAL */

/* ---------------- 兜底轮询：USB / 链路超时 ---------------- */
static void sv_poll_cb(struct k_work *work) {
    struct k_work_delayable *dwork = CONTAINER_OF(work, struct k_work_delayable, work);
    bool chg = sv_vbus_present();

    if (chg != self_charging) {
        self_charging = chg;
#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
        st_lock();
        g_state.charging_central = chg;
        st_unlock();
        sv_schedule();
#if IS_ENABLED(CONFIG_ZMK_SPLIT_RELAY_EVENT)
        sv_relay_soon();
#endif
#else
        sv_schedule();
#endif
    }

#if !IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    /* peripheral 没有 USB 事件：每 2s 让 render 重算一次链路状态 */
    sv_schedule();
#endif

    k_work_reschedule(dwork, K_MSEC(POLL_PERIOD_MS));
}

K_WORK_DELAYABLE_DEFINE(sv_poll, sv_poll_cb);

/* ---------------- 初始化 ---------------- */
static void sv_build_ui(lv_obj_t *parent) {
#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    for (int i = 0; i < SV_ROWS; i++) {
        l_lines[i] = add_label(parent, &lv_font_montserrat_18, 4, LINE_Y0 + i * LINE_DY);
    }
#else
    l_tag_self = add_label(parent, &lv_font_montserrat_10, TAG_SELF_X, 12);
    lv_label_set_text(l_tag_self, "L");

    l_batt_self = add_label(parent, &lv_font_montserrat_22, BATT_SELF_X, 1);

    l_tag_other = add_label(parent, &lv_font_montserrat_10, TAG_OTHER_X, 12);
    lv_label_set_text(l_tag_other, "R");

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
    self_charging = sv_vbus_present();
    /* 插着电时 VDDH 的百分比不可信，宁可先显示 CHG / -- */
    have_self_batt = !self_charging && (self_batt > 0);

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    st_lock();
    g_state.batt_central = self_batt;
    g_state.batt_valid = have_self_batt ? 1 : 0;
    g_state.charging_central = self_charging;
    g_state.layer = (uint8_t)zmk_keymap_highest_layer_active();
    strcpy(g_state.lines[0], "waiting");
    strcpy(g_state.lines[1], "for");
    strcpy(g_state.lines[2], "host...");
    g_state.short_line[0] = '\0';
    st_unlock();

    sv_update_conn();
#else
    last_relay_ms = 0;
    have_relay = false;
#endif

    sv_render();

#if IS_ENABLED(CONFIG_ZMK_SPLIT_RELAY_EVENT) && IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    sv_relay_start();
#endif

    k_work_reschedule(&sv_poll, K_MSEC(500));

    return scr;
}
