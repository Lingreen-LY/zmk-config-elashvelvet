/*
 * split_view - 双屏（Velvet46）
 *
 * 中央(右半)：状态屏；收电脑文本并通过 relay 发给左半
 * 外围(左半)：3 行终端；通过 relay 把充电位 + 心跳发给中央
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>

#include <zmk/event_manager.h>

/* 3 行 x 15 列（Montserrat 18，160px 宽大约放得下 15 个字符） */
#define SV_COLS 15
#define SV_ROWS 3
/* 状态屏最底下那一行（电脑用 03 帧推） */
#define SV_SHORT 18

/* central -> peripheral：3 行文字 */
struct split_view_text {
    char lines[SV_ROWS][SV_COLS + 1];
};

/* peripheral -> central：充电位 + 2s 心跳 */
struct split_view_periph {
    uint8_t charging;
};

ZMK_EVENT_DECLARE(split_view_text);
ZMK_EVENT_DECLARE(split_view_periph);

/* 修饰键位（central 内部用，和 zmk_mod_flags_t 解耦） */
#define SV_MOD_CTRL BIT(0)
#define SV_MOD_SHIFT BIT(1)
#define SV_MOD_ALT BIT(2)
#define SV_MOD_GUI BIT(3)
