idf_component_register(
    SRCS
        "main.c"
        "alarm.c"
        "remind.c"
        "notes.c"
        "news.c"
        "talk.c"
        "see.c"
        "mic.c"
        "config.c"
        "recognizer.c"
        "console_cmds.c"
        "net.c"
        "web.c"
        "https.c"
        "stt.c"
        "ctrl.c"
        "assistant.c"
        "speaker.c"
        "tts.c"
        "tts_cache.c"
        "display.c"
        "led.c"
        "microww.cc"
        "wakelog.c"
        "fwupdate.c"
    INCLUDE_DIRS "."
    REQUIRES esp_driver_i2s console esp_partition esp_app_format esp_timer
             esp_wifi esp_netif esp_event nvs_flash esp_http_server esp_http_client mbedtls esp-tls esp_driver_gpio esp_rom app_update esp_lcd esp_driver_i2c
             microfrontend
    EMBED_TXTFILES "../data/config.json" "www/index.html"
    EMBED_FILES "../models/klavdia.tflite"
)
