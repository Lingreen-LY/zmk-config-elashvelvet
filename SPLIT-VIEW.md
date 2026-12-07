# split_view —— Velvet46 双屏状态屏

把原来 ZMK 内置状态屏换成两块各干各的屏：

```
┌──────────── LEFT（peripheral，无 USB 栈）────────────┐   ┌──────── RIGHT（central）────────┐
│  L 87        R 64                  USB              │   │  now playing                    │
│  ──────────────────────────────────────────────     │   │  Weird Fishes                   │
│  L2                              SHIFT              │   │  Radiohead                      │
│  ──────────────────────────────────────────────     │   │                                 │
│  > build #431                                      │   │                                 │
└─────────────────────────────────────────────────────┘   └─────────────────────────────────┘
```

- **右（central）**：raw HID 收电脑推来的文本，直接显示；同时把状态 + 文本用
  `ZMK_SPLIT_RELAY_EVENT` 转发给左半（每 3 秒心跳一次）。
- **左（peripheral）**：显示 L/R 两个电量、host 连接方式、层号、修饰键、底部一行文字。

## 左屏元素（160 x 68）

| 元素 | 位置 | 含义 |
| --- | --- | --- |
| `L 87` | (2,12) `L` + (12,1) 数字，Montserrat 22 | 左半自己的电量；插着 USB 时改成 `CHG` |
| `R 64` | (60,12) `R` + (70,1) 数字 | 右半（central）的电量；充电时 `CHG` |
| `USB` / `BT0..BT4` / `--` | 右上 (−4,8)，Montserrat 10 | **键盘当前连到哪台主机**（central 的 endpoint） |
| 层号 `L0..L7` | (4,27)，Montserrat 18 | 当前最高激活层（0 起） |
| `SHIFT` / … / `NO LINK` | 右上 (−4,32)，Montserrat 10 | 显式修饰键；relay 断了显示 `NO LINK` |
| 动态行 | (4,48)，Montserrat 14 | 电脑推的第 3 行 |
| 分隔线 | y=25 / y=45 | 纯视觉分区 |

说明：

- **电量不是“电量计”**。nice_nano 用 `zmk,battery-nrf-vddh` 量 VDDH 供电轨，插 USB 时
  VDDH 被顶到 ~4.6–4.8V，`lithium_ion_mv_to_pct()` 会直接给 100%。所以固件在 USB
  供电期间**丢弃电池采样**，改显示 `CHG`；拔掉后显示充电前最后一个可信值，等下一次采样刷新。
- **`USB` / `BTn` 是 host 连接方式，不是“USB 插没插”**。它的来源是
  `zmk_endpoint_get_selected()`：USB 真的枚举成 HID 才是 `USB`，否则显示当前 BLE profile；
  没连主机显示 `--`。`BTn` 的编号和 keymap 里的 `BT_SEL n` 一致。
- **`NO LINK`** 表示左半超过 10s 没收到 relay（右半关机 / 无线断开）。左屏所有 relay 数据
  这时都是陈旧的，所以用 `NO LINK` 顶掉修饰键那一格。

## 刷新策略

这块屏是 1-bit Memory LCD，静态画面几乎不耗电，耗电的是“重画”。所以：

1. **所有 label 走 `label_set()`**：先 `lv_label_get_text()` + `strcmp`，只有文本真的变了才
   调 `lv_label_set_text()`。LVGL 的 `set_text()` 内部是无条件 `lv_obj_invalidate()`，
   不做这个比较的话，3 秒心跳和重复文本都会把整屏标脏重画。
2. **事件驱动 + 两档兜底**：
   - 层 / 修饰键 / 电量 / host 连接方式 / 电脑文本 → 事件触发，120ms 去抖后 relay；
   - 左半每 **2s** 轮询一次：检查 VBUS（插拔 USB）和 relay 超时（翻 `NO LINK`）；
   - 中央每 **3s** 心跳一次，只为了让左半知道链路还活着。
3. **LVGL 节拍 100ms**（`CONFIG_ZMK_DISPLAY_TICK_PERIOD_MS=100`，默认是 10ms/100Hz）。
   界面没有动画，最多多 100ms 延迟，空转唤醒次数除以 10。
4. **VCOM 的 33ms 是驱动的事**（`serial-vcom-interval`），面板硬需求，不要动。

## 文件

| 文件 | 作用 |
| --- | --- |
| `src/split_view.c` | 全部逻辑（widget + relay + raw HID + 状态 + 轮询） |
| `src/split_view_event.h` | relay 用的状态结构（≤240 字节） |
| `src/Kconfig` | `CONFIG_SPLIT_VIEW` |
| `CMakeLists.txt` / `Kconfig` | 把仓库变成 Zephyr 模块（`build.cmake` / `build.kconfig`） |
| `boards/shields/split_view/` | shield 定义（Kconfig.shield / overlay / zmk.yml） |
| `config/velvet.conf` | 显示相关的所有 Kconfig（CUSTOM 屏、字体、节拍、RAW_HID） |
| `build.yaml` | 两个半边的构建矩阵（右半多了 `raw_hid_adapter`） |
| `tools/bridge.py` | 电脑侧网关 |

## 协议（raw HID，64 字节一帧）

| 帧 | 长度 | 含义 |
| --- | --- | --- |
| `01` + 3×15 字节 | 46 | 右屏三行整屏覆盖 |
| `02` + 行号 + 15 字节 | 17 | 右屏单行更新（行号 0–2） |
| `03` + 18 字节 | 19 | 左屏底部那一行 |

字符串按 ASCII，长度不足补空格，超长截断。relay 的内部结构对电脑不可见。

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
python tools\bridge.py --clock          # 每 5 秒把时间推到右屏第一行
python tools\bridge.py --watch todo.txt # 把文件前三行推到右屏
```

`--dry-run` 不需要键盘，也不装 hidapi，只打印帧。

## 踩过的坑（改这个模块前先看）

1. **shield 的 `.overlay` 会过 C 预处理器**：注释必须用 `//` 或 `/* */`，写 `#` 会被当成预处理指令，dtc 报
   `parse error: expected '/' or label reference (&foo)`。
2. **模块里的 C 文件拿不到 ZMK 的 include**：ZMK 只做了 `target_include_directories(app PRIVATE include)`，
   外部 library 不继承。必须 `zephyr_library_include_directories(${CMAKE_SOURCE_DIR}/include)`。
3. **`zmk_display_status_screen()` 会撞车**：`nice_view` shield 自带一个竖排状态屏，
   只要 `CONFIG_NICE_VIEW_WIDGET_STATUS` 开着就会和本模块重复定义 → 必须设成 `n`。
4. **peripheral 上没有 keymap / hid / 层事件**：`app/CMakeLists.txt` 里那一大块全在
   `if ((NOT ZMK_SPLIT) OR ZMK_SPLIT_ROLE_CENTRAL)` 内。左半代码里
   不能引用 `zmk_keymap_highest_layer_active()`、`zmk_hid_get_explicit_mods()`、
   `zmk_endpoint_get_selected()`，也不能订阅 `zmk_layer_state_changed` / `zmk_endpoint_changed` 等事件，
   否则链接期报 undefined reference。同理 `CONFIG_ZMK_WPM` 只能写在 central 的 conf 里
   （左半开了会连带 wpm.c 引用 keycode 事件而挂）。
5. **LVGL label 要显式开**：`CONFIG_LV_USE_LABEL=y`，否则 `lv_label_create/set_text` 未定义。
6. **`lv_label_set_text()` 是无条件 invalidate**：不要在事件回调里无脑把所有 label 重设一遍，
   用 `label_set()` 先比较，否则心跳/重复文本会一直重画。

## 已知限制

- **插着 USB 时电量显示 `CHG`**：VDDH 被 USB 顶高，百分比没有参考价值；想看真实电量要拔线。
- **左半的 USB 检测靠 nRF 的 VBUS 位**（`nrf_power_usbregstatus_vbusdet_get`），不启用 USB 协议栈，
  所以左半不会被电脑认成第二个键盘。
- **左半的层号 / 修饰键 / host 连接方式都靠 relay**：链路断了会停在最后一帧并显示 `NO LINK`。
- **BLE 下 raw HID 也能用**，但要重新配对，而且主机侧要能写 BLE HID output report；
  Windows 上比 USB 折腾，建议先 USB 跑通。
- **字号想换**：改 `config/velvet.conf` 里的 `CONFIG_LV_FONT_MONTSERRAT_*` 和
  `split_view.c` 里的字号/坐标，同时注意 68px 高度放不放得下。
- **内存**：`CONFIG_LV_Z_MEM_POOL_SIZE=8192` 已经比默认大，如果加动画之类的东西记得再加。
