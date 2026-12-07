# split_view：Velvet46 双屏状态屏（自定义自定义状态屏）
if(CONFIG_SPLIT_VIEW)
  zephyr_library()
  zephyr_library_sources(src/split_view.c)
endif()
