idf_component_register(SRCS "main.c" "effects.c" "badapple.c" "lyric.c"
                            "super8.c" "pocket_lyric.c" "mp3_player.c"
                       INCLUDE_DIRS "."
                       EMBED_FILES "badapple.bin"
                       REQUIRES waveshare__esp32_s3_touch_amoled_1_8
                                esp_lcd esp_driver_gpio esp_driver_i2c
                                esp_io_expander esp_timer esp_psram nvs_flash
                                esp_codec_dev
                                pocket_runtime pocket_guest_quickjs
                                pocket_display_esp_lcd pocket_runner)

# Prebuilt PocketJS lyric bundle (tools/build_pocket_bundle.sh);
# embedding is offline and needs no Bun at firmware build time.
pocketjs_embed_bundle(
    TARGET ${COMPONENT_LIB}
    NAME lyric
    BUNDLE "../pocket/lyric.pkb"
    PROFILE_EXPORT_DIR "../pocket/profile-export")
