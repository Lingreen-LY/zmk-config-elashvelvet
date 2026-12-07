# split_view：Velvet46 双屏状态屏
#
# 说明：
# - 用 zephyr_library_include_directories(${CMAKE_SOURCE_DIR}/include) 拿到
#   ZMK app 的 include（zmk/display.h 等），这是 ZMK 自家 shield 的写法。
# - 状态屏由本模块提供，因此 config/velvet.conf 里把
#   CONFIG_NICE_VIEW_WIDGET_STATUS 关掉，避免 nice_view shield 也定义
#   一份 zmk_display_status_screen()（会 multiple definition）。
if(CONFIG_SPLIT_VIEW)
  zephyr_library()
  zephyr_library_include_directories(${CMAKE_SOURCE_DIR}/include)
  zephyr_library_sources(src/split_view.c)
endif()
