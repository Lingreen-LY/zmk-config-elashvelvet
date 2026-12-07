# split_view —— Velvet46 双屏（状态屏在 central，终端在 peripheral）

分工按“数据在哪一边”来：

```
┌──────── RIGHT（central，右半）────────┐   ┌──────── LEFT（peripheral，左半）────────┐
│  L 87        R 64            USB     │   │  now playing                            │
│  ──────────────────────────────────  │   │  Weird Fishes                           │
│  L2                          SHIFT   │   │  Radiohead                              │
│  ──────────────────────────────────  │   │                                         │
│  > build #431                        │   │                                         │
└──────────────────────────────────────┘   └─────────────────────────────────────────┘
        状态屏：全部本地数据                        3 行终端：只显示 host 文字
```

- **右（central）**：状态屏。L/R 电量、host 连接方式、层号、修饰键、split 链路、底部一行
  （电脑用 `03` 帧推）。所有数据都在本地，layer/mods 是零延迟。
- **左（peripheral）**：3 行 × 15 字符的终端，只显示电脑推来的文字。
- 左半通过一个 2 字节的 peripheral→central relay 把「是否在充电」和 2 秒心跳发给右半。

## 右屏元素（160 x 68）

| 元素 | 位置 | 含义 |
| --- | --- | --- |
| `L 87` | (0,12) `L` + (10,1) 数字，Montserrat 22 | **左半**的电量（central 通过 BAS 拿）；充电时 `CHG`，左半离线时 `--` |
| `R 64` | (64,12) `R` + (74,1) 数字 | **右半自己**的电量；插 USB 时 `CHG` |
| `USB` / `BT0..BT4` / `--` | 右上 (−4,8)，Montserrat 10 | 键盘当前连到哪台主机（central 的 endpoint）；`BTn` 和 keymap 的 `BT_SEL n` 一致 |
| 层号 `L0..L7` | (4,27)，Montserrat 18 | 当前最高激活层（0 起） |
| `SHIFT` / … | 右上 (−4,32)，Montserrat 10 | 显式修饰键 |
| 底部一行 | (4,48)，Montserrat 14 | 电脑用 `03` 帧推的文字；左半离线时显示 `NO LINK` |
| 分隔线 | y=25 / y=45 | 纯视觉分区 |

## 左屏（peripheral）

只有 3 行 Montserrat 18，y = 2 / 24 / 46，x = 4。内容来自 central 的 relay；
没有 host 文字时停在 `waiting / for / host...`。

## 数据流

```
host ──raw HID(64B)──► central
   ├─ 01/02 帧：3 行文字 → g.lines → relay svt（120ms 去抖）→ peripheral 3 行
   └─ 03 帧：底部一行 → central 自己显示（不 relay）

central（本地）
   ├─ layer / mods / endpoint → 直接重画右屏
   ├─ 自己的电量：zmk_battery_state_changed
   └─ 左半的电量：zmk_peripheral_battery_state_changed（BAS）

peripheral ──relay svp（charging + 2s 心跳）──► central
```

- 右屏的 `L CHG` 来自左半发来的 charging 位；左半充电时 BAS 会报假 100，
  右半在 charging 期间直接丢弃 BAS 采样，保留充电前的最后一个可信值。
- 左半的 BAS 断开事件（level=0）会把 `L` 立刻置 `--`，不用等心跳超时。
- 左半超过 10 秒没有 `svp` 心跳 → 右屏底部显示 `NO LINK`、`L --`。

## 刷新策略

1. **`label_set()` dirty-check**：`lv_label_get_text()` + `strcmp`，只有文本变了才
   `lv_label_set_text()`。LVGL 的 `set_text()` 内部是无条件 invalidate 的，不做比较
   就会“没变也重画”。
2. **右屏**：事件驱动（layer/mods/endpoint/battery/BAS/relay）+ 2 秒轮询兜底
   （USB 插拔、左半心跳超时）。
3. **左屏**：只在 `svt` 文字变化时重画；另有一个 2 秒心跳 `svp` 发给右半。
4. **LVGL 节拍 100ms**（`CONFIG_ZMK_DISPLAY_TICK_PERIOD_MS=100`，默认 10ms/100Hz）。
5. **VCOM 的 33ms 是驱动的事**（`serial-vcom-interval`），面板硬需求，不要动。

## 文件

| 文件 | 作用 |
| --- | --- |
| `src/split_view.c` | 全部逻辑（按角色分成 central / peripheral 两块） |
| `src/split_view_event.h` | 两个 relay 结构：`split_view_text`（3 行）、`split_view_periph`（充电位） |
| `src/Kconfig` | `CONFIG_SPLIT_VIEW` |
| `CMakeLists.txt` / `Kconfig` | 把仓库变成 Zephyr 模块（`build.cmake` / `build.kconfig`） |
| `boards/shields/split_view/` | shield 定义（Kconfig.shield / overlay / zmk.yml） |
| `config/velvet.conf` | 显示相关的所有 Kconfig（CUSTOM 屏、字体、节拍、RAW_HID） |
| `build.yaml` | 两个半边的构建矩阵（右半多了 `raw_hid_adapter`） |
| `tools/bridge.py` | 电脑侧网关 |

## 协议（raw HID，64 字节一帧）

| 帧 | 长度 | 含义 |
| --- | --- | --- |
| `01` + 3×15 字节 | 46 | 左屏三行整屏覆盖 |
| `02` + 行号 + 15 字节 | 17 | 左屏单行更新（行号 0–2） |
| `03` + 18 字节 | 19 | 右屏底部那一行（central 自己显示，不转发） |

字符串按 ASCII，长度不足补空格，超长截断。relay 的内部结构对电脑不可见。

## relay 事件

| 事件 | 方向 | 标识 | 内容 |
| --- | --- | --- | --- |
| `split_view_text` | central → peripheral | `svt` | `char lines[3][16]` |
| `split_view_periph` | peripheral → central | `svp` | `uint8_t charging`（同时是 2s 心跳） |

标识长度必须 ≤ `CONFIG_ZMK_SPLIT_RELAY_EVENT_TYPE_NAME_LEN - 1`（默认 3 字符）。

## 编译

### 路线 A：GitHub Actions（和以前一样）

```bash
git add -A && git commit -m "split_view" && git push
```

Actions 跑完在 artifact 里下载 `velvet_left` / `velvet_right` 的 uf2。

### 路线 B：本地 west

这台机器已有 `ws`（west + cmake + ninja），但**还没装 Zephyr SDK**：

```powershell
cd C:\Personal_Programs\外设\Velvet46\ws
.\.venv\Scripts\west.exe sdk install -t arm-zephyr-eabi   # 约 1.3 GB，一次就好
.\.venv\Scripts\west.exe update                           # 拉齐 zmk + zephyr + 模块
```

然后：

```powershell
.\.venv\Scripts\west.exe build -p -b nice_nano//zmk -d build\right -- `
  -DSHIELD="velvet_right nice_view split_view raw_hid_adapter" `
  -DZMK_CONFIG=C:\Personal_Programs\外设\Velvet46\zmk-config-elashvelvet\config `
  -DZMK_EXTRA_MODULES=C:\Personal_Programs\外设\Velvet46\zmk-config-elashvelvet
```

左半把 shield 换成 `velvet_left nice_view split_view`、`-d build\left`。

## 刷机

1. 拔线 → 按住复位键（或双击 RST）→ 出现 `NICENANO` 盘。
2. 先把 `velvet_left.uf2` 拖到左半，再把 `velvet_right.uf2` 拖到右半。
3. 右半插 USB（**raw HID 走 USB 最稳**），左半无线。

## 电脑侧

```powershell
pip install hidapi
python tools\bridge.py --list           # 确认能看到 usage_page=0xFF60 的设备
python tools\bridge.py --demo           # 两帧轮流推，验证整条链路
python tools\bridge.py --clock          # 每 5 秒把时间推到左屏第一行
python tools\bridge.py --watch todo.txt # 把文件前三行推到左屏
python tools\bridge.py --short "> music" # 推到右屏底部那一行
```

`--dry-run` 不需要键盘，也不装 hidapi，只打印帧。

## 踩过的坑（改这个模块前先看）

1. **shield 的 `.overlay` 会过 C 预处理器**：注释必须用 `//` 或 `/* */`，写 `#` 会被当成预处理指令，dtc 报
   `parse error: expected '/' or label reference (&foo)`。
2. **模块里的 C 文件拿不到 ZMK 的 include**：ZMK 只做了 `target_include_directories(app PRIVATE include)`，
   外部 library 不继承。必须 `zephyr_library_include_directories(${CMAKE_SOURCE_DIR}/include)`。
3. **`zmk_display_status_screen()` 会撞车**：`nice_view` shield 自带一个竖排状态屏，
   只要 `CONFIG_NICE_VIEW_WIDGET_STATUS` 开着就会和本模块重复定义 → 必须设成 `n`。
4. **peripheral 上没有 keymap / hid / endpoint**：`app/CMakeLists.txt` 里那一大块全在
   `if ((NOT ZMK_SPLIT) OR ZMK_SPLIT_ROLE_CENTRAL)` 内。左半代码里不能引用
   `zmk_keymap_highest_layer_active()`、`zmk_hid_get_explicit_mods()`、`zmk_endpoint_get_selected()`，
   也不能订阅 `zmk_layer_state_changed` / `zmk_endpoint_changed`，否则链接期报 undefined reference。
   `CONFIG_ZMK_WPM` 同理只能放在 central 的 conf 里。
5. **LVGL label 要显式开**：`CONFIG_LV_USE_LABEL=y`，否则 `lv_label_create/set_text` 未定义。
6. **`lv_label_set_text()` 是无条件 invalidate**：事件回调里不要无脑把所有 label 重设一遍，
   用 `label_set()` 先比较，否则心跳/重复文本会一直重画。
7. **relay 事件名 ≤ 3 字符**：`CONFIG_ZMK_SPLIT_RELAY_EVENT_TYPE_NAME_LEN` 默认 4（含结尾 0），
   所以 `svt` / `svp` 刚好；再长会编译期 BUILD_ASSERT 失败。
8. **`ZMK_RELAY_EVENT_PERIPHERAL_TO_CENTRAL` 在 central 侧是空宏**：它只能在 peripheral 的代码里用；
   central 侧用 `ZMK_RELAY_EVENT_HANDLE` 收。

## 已知限制

- **左屏只有 3 行文字**：左半自己的电量/层号不再显示，全部搬到右屏。
- **左半充电时右屏显示 `L CHG`**：靠 left→right 的 charging 位；BAS 的假 100 被丢弃。
  如果左半开机时就在充电，右屏 `L` 会先 `--`，等左半拔线并重新采样后才出数字。
- **左半的 USB 检测靠 nRF 的 VBUS 位**（`nrf_power_usbregstatus_vbusdet_get`），
  不启用 USB 协议栈，所以左半不会被电脑认成第二个键盘。
- **BLE 下 raw HID 也能用**，但要重新配对，而且主机侧要能写 BLE HID output report；
  Windows 上比 USB 折腾，建议先 USB 跑通。
- **字号想换**：改 `config/velvet.conf` 里的 `CONFIG_LV_FONT_MONTSERRAT_*` 和
  `split_view.c` 里的字号/坐标，同时注意 68px 高度放不放得下。
- **内存**：`CONFIG_LV_Z_MEM_POOL_SIZE=8192` 已经比默认大，如果加动画之类的东西记得再加。
