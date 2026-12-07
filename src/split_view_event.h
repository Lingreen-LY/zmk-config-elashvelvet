/*
 * split_view - 双屏自定义状态屏（Velvet46）
 *
 * 中央(右半)负责：收 raw HID 文本、画右屏、把状态通过 split relay 推给左半
 * 外围(左半)负责：画左屏（两块固定区 + 一行动态），数据来自 relay + 本地电量
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>

#include <zmk/event_manager.h>

/* 右屏：3 行 x 15 列（Montserrat 18，160px 宽大约放得下 15 个字符） */
#define SV_COLS 15
#define SV_ROWS 3
/* 左屏底部那一行动态文字 */
#define SV_SHORT 18

struct split_view_state {
    uint8_t layer;           /* 当前层编号（中央） */
    uint8_t mods;            /* SV_MOD_* 位掩码（中央） */
    uint8_t batt_central;    /* 中央电量（外围把它当"另一半"显示） */
    uint8_t charging_central;
    uint8_t batt_valid;      /* batt_central 是否已经是一个有效采样 */
    char conn[8];            /* host 连接方式：USB / BT0..BT4 / --（中央） */
    char lines[SV_ROWS][SV_COLS + 1];
    char short_line[SV_SHORT + 1];
};

ZMK_EVENT_DECLARE(split_view_state);

/* 修饰键位（和 zmk_mod_flags_t 解耦，方便走 relay） */
#define SV_MOD_CTRL BIT(0)
#define SV_MOD_SHIFT BIT(1)
#define SV_MOD_ALT BIT(2)
#define SV_MOD_GUI BIT(3)
