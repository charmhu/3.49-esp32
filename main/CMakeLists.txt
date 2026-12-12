idf_component_register(
    SRCS "main.c"
         "bsp_i2c.c"
         "bsp_lcd.c"
         "bsp_touch.c"
         "selftest.c"
         "ui_test.c"
    INCLUDE_DIRS ".")

# LVGL demo 源文件需要这个宏才能用 #include "lvgl.h" 的简化写法
if(LV_DEMOS_SOURCES)
    set_source_files_properties(
        ${LV_DEMOS_SOURCES}
        PROPERTIES COMPILE_OPTIONS
        -DLV_LVGL_H_INCLUDE_SIMPLE)
endif()
