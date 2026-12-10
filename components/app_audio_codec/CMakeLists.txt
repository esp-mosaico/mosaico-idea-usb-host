idf_component_register(
    SRCS "app_audio_codec.c" "app_audio_file_info.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_common
    PRIV_REQUIRES esp_audio_codec media_lib_sal heap esp_hw_support)
