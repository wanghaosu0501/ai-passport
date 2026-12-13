idf_component_register(
    SRCS "main.c"
         "player_ui.c"
         "settings.c"
         "ui_font_cjk16.c"
         "ui_font_cjk24.c"
    INCLUDE_DIRS "."
    REQUIRES bsp player lvgl esp_timer nvs_flash
)
