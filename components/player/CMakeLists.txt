idf_component_register(
    SRCS
        "src/music_assets.c"
        "src/player.c"
    INCLUDE_DIRS "include"
    REQUIRES bsp
    PRIV_REQUIRES esp_audio_codec esp_partition esp_timer
)
