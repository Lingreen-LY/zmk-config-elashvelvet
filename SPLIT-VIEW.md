# split_view —— Velvet46 双屏状态屏

把原来 ZMK 内置状态屏换成两块各干各的屏：

```
┌──────────── LEFT（peripheral，无 USB 栈）────────────┐   ┌──────── RIGHT（central）────────┐
│  87           64                    LINK            │   │  now playing                    │
│  ──────────────────────────────────────────────     │   │  Weird Fishes                   │
│  LOWER                            SHIFT             │   │  Radiohead                      │
│  ──────────────────────────────────────────────     │   │                                 │
│  > build #431                                      │   │                                 │
└─────────────────────────────────────────────────────┘   └─────────────────────────────────┘
   上 2/3：两个电量数字（充电带 +）+ 层名 / 智能行            整块 3 行 x 15 字符
   下 1/3：一行动态文字（来自电脑，经 central 转发）
```

- **右（central）**：raw HID 收电脑推来的文本，直接显示；同时把状态 + 文本用
  `ZMK_SPLIT_RELAY_EVENT` 转发给左半（每 3 秒心跳一次）。
- **左（peripheral）**：显示自己电量 + 右半电量、当前层、修饰键或 WPM、底部一行文字。

## 文件

| 文件 | 作用 |
| --- | --- |
| `src/split_view.c` | 全部逻辑（widget + relay + raw HID + 状态） |
| `src/split_view_event.h` | relay 用的状态结构（≤240 字节） |
| `src/Kconfig` | `CONFIG_SPLIT_VIEW` |
| `CMakeLists.txt` / `Kconfig` | 把仓库变成 Zephyr 模块（`build.cmake` / `build.kconfig`） |
| `boards/shields/split_view/` | shield 定义（Kconfig.shield / overlay / zmk.yml） |
| `config/velvet.conf` | 显示相关的所有 Kconfig（CUSTOM 屏、字体、RAW_HID 帧长） |
| `build.yaml` | 两个半边的构建矩阵（右半多了 `raw_hid_adapter`） |
| `tools/bridge.py` | 电脑侧网关 |

## 界面规格（160 x 68）

| 元素 | 字体 | 位置 |
| --- | --- | --- |
| 左：自己的电量 | Montserrat 22 | (6, 1) |
| 左：右半电量 | Montserrat 22 | (62, 1) |
| 左：链路状态 `LINK` / `--` | Montserrat 10 | 右上角 |
| 左：层名 | Montserrat 18 | (4, 27) |
| 左：修饰键 / WPM | Montserrat 10 | 右上 (y=32) |
| 左：动态行 | Montserrat 14 | (4, 48) |
| 左：两条分隔线 | 1px | y=25 / y=45 |
| 右：三行文本 | Montserrat 18 | (4, 2) / (4, 24) / (4, 46) |

Montserrat 18 下 **一行大约只放得下 15 个 ASCII 字符**，这是 160px 宽度的硬限制。
想多放字就把 `SV_COLS` 和字体一起改（比如 14px / 18 字符）。

## 协议（raw HID，64 字节一帧）

| 帧 | 长度 | 含义 |
| --- | --- | --- |
| `01` + 3×15 字节 | 46 | 右屏三行整屏覆盖 |
| `02` + 行号 + 15 字节 | 17 | 右屏单行更新（行号 0–2） |
| `03` + 18 字节 | 19 | 左屏底部那一行 |

字符串按 ASCII，长度不足补空格，超长截断。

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
   `if ((NOT CONFIG_ZMK_SPLIT) OR CONFIG_ZMK_SPLIT_ROLE_CENTRAL)` 内。左半代码里
   不能引用 `zmk_keymap_highest_layer_active()`、`zmk_hid_get_explicit_mods()`、`zmk_wpm_get_state()`，
   也不能订阅 `zmk_layer_state_changed` 等事件，否则链接期报 undefined reference。
   同理 `CONFIG_ZMK_WPM` 只能在 `velvet_right.conf` 里开（左半开了会连带 wpm.c 引 keycode 事件而挂）。
5. **LVGL label 要显式开**：`CONFIG_LV_USE_LABEL=y`，否则 `lv_label_create/set_text` 未定义。

## 已知限制 / 调参

- **左半自己的充电检测不到**：peripheral 没有启用 USB 设备栈，`zmk_usb_is_powered()`
  恒为 false，所以左边那个数字永远不会带 `+`。右半（central）会。
- **左半的层名/修饰键/WPM 靠 relay**：链路断了会停在最后一帧（`LINK` 变 `--`）。
- **BLE 下 raw HID 也能用**，但要重新配对，而且主机侧要能写 BLE HID output report；
  Windows 上比 USB 折腾，建议先 USB 跑通。
- **层名表写死在 `layer_name()`**：改键位层顺序时一起改。
- **字号想换**：改 `config/velvet.conf` 里的 `CONFIG_LV_FONT_MONTSERRAT_*` 和
  `split_view.c` 里的 `&lv_font_montserrat_18`，同时注意 68px 高度放不放得下。
- **内存**：`CONFIG_LV_Z_MEM_POOL_SIZE=8192` 已经比默认大，如果加动画之类的东西记得再加。
