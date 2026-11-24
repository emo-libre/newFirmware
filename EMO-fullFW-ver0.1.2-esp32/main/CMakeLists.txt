idf_component_register(
    SRCS
        "app_main.c"
        # K210 link: transport, coordinator, boot
        "k210_uart.c"
        "k210_spi.c"
        "k210_link.c"
        "k210_boot.c"
        "k210_file.c"
        # robot functions
        "microphone.c"
        "speaker.c"
        "video.c"
        "servo.c"
        "legs.c"
        "mot_sync.c"
        "battery.c"
        "k210_controls.c"
        # network
        "net.c"
        "settings.c"
        "host_stream.c"
        "http_server.c"
        "rest_api.c"
    INCLUDE_DIRS "."
    EMBED_TXTFILES "web/index.html" "web/style.css" "web/app.js"
    REQUIRES
        nvs_flash
        esp_driver_gpio
        esp_driver_uart
        esp_driver_spi
        esp_ringbuf
        esp_wifi
        esp_netif
        esp_event
        esp_http_server
        esp_timer
        esp_hw_support
        esp_adc
        esp_driver_ledc
        spiffs
        mbedtls
        espressif__cjson
)

# Key for the K210 files the SD card hands over encrypted (profile.json). It is not in
# the repository: put EMO_PROFILE_KEY=... in <project>/.env (see .env.example) or set it
# in the environment. Without it the firmware never decrypts anything (k210_file.c).
set(emo_key "$ENV{EMO_PROFILE_KEY}")
set(emo_env "${PROJECT_DIR}/.env")
if(EXISTS "${emo_env}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${emo_env}")   # edit .env -> reconfigure
    if(emo_key STREQUAL "")
        file(STRINGS "${emo_env}" emo_lines REGEX "^[ \t]*EMO_PROFILE_KEY[ \t]*=")
        if(emo_lines)
            list(GET emo_lines 0 emo_line)
            string(REGEX REPLACE "^[ \t]*EMO_PROFILE_KEY[ \t]*=" "" emo_key "${emo_line}")
            string(STRIP "${emo_key}" emo_key)
            string(REGEX REPLACE "^\"(.*)\"$" "\\1" emo_key "${emo_key}")
            string(REGEX REPLACE "^'(.*)'$" "\\1" emo_key "${emo_key}")
        endif()
    endif()
endif()
string(LENGTH "${emo_key}" emo_key_len)
if(emo_key_len GREATER 16)
    message(FATAL_ERROR "EMO_PROFILE_KEY is ${emo_key_len} characters: AES-128 takes at most 16")
elseif(emo_key MATCHES "[\"\\\\]")
    message(FATAL_ERROR "EMO_PROFILE_KEY must not contain \" or \\")
elseif(emo_key_len GREATER 0)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE "EMO_PROFILE_KEY=\"${emo_key}\"")
    message(STATUS "EMO: profile.json key set (${emo_key_len} chars)")
else()
    message(WARNING "EMO: no EMO_PROFILE_KEY (.env): an encrypted profile.json on the K210 SD card "
                    "cannot be read, so the motion list cannot be built from it")
endif()
