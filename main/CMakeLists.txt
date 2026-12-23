idf_component_register(SRCS "wifi_audio.c" "microphone_module.c" "haptic.c" "alarm.c" "pomodoro.c" "module_manager.c" "speaker_module.c" "camera_preview.c" "camera_module.c" "usb_audio.c" "wallpaper.c" "sd_bulk_read.c" "ebook.c" "bt_audio.c" "jpeg_codec.c" "firmware_update.c" "u4_ota_host.c" "main.c"
                              "sd_card.c"
                              "lock_animation.c"
                              "video_mjpeg.c"
                              "video_wav.c"
                              "video_seek_index.c"
                              "video_library.c"
                              "video_player.c"
                              "thumb_cache.c"
                              "image_viewer.c"
                              "pmic_axp2101.c"
                              "rtc_clock.c"
                              "motion_sensor.c"
                              "third_party/bmi270/bmi2.c"
                              "third_party/bmi270/bmi270.c"
                              "screen_power.c"
                              "ambient_light.c"
                              "system_power.c"
                              "player_settings.c"
                              "bt_link.c"
                              "bt_audio_stream.c"
                              "u4_power.c"
                              "volume_keys.c"
                              "music_library.c"
                              "audio_player.c"
                              "audio_output.c"
                              "audio_pcm.c"
                              "audio_mp3.c"
                              "cs43131.c"
                              "lyric_parser.c"
                              "cover_loader.c"
                              "music_background.c"
                              "music_player_adapter.c"
                              "ui/ui_fonts.c"
                              "ui/ui_boot.c"
                              "ui/ui_common.c"
                              "ui/ui_statusbar.c"
                              "ui/ui_lockscreen.c"
                              "ui/ui_music_player.c"
                              "ui/ui_video_player.c"
                              "ui/ui_image_viewer.c"
                              "ui/ui_ebook.c"
                              "ui/ui_usb_audio.c"
                              "ui/ui_camera.c"
                              "ui/ui_clock_mode.c"
                              "ui/ui_alarm_page.c"
                              "ui/ui_notify_bar.c"
                              "ui/ui_mode_panel.c"
                              "ui/ui_adj_panel.c"
                              "ui/ui_settings.c"
                              "ui/ui_clock_settings.c"
                              "ui/ui_motion_settings.c"
                              "ui/ui_bluetooth_settings.c"
                              "ui/ui_wifi_settings.c"
                              "ui/ui_lock_wallpaper_settings.c"
                              "ui/ui_wallpaper_picker.c"
                              "ui/ui_manager.c"
                              "ui/ui_power_dialog.c"
                              "ui/ui_fw_update_dialog.c"
                    INCLUDE_DIRS "." "ui" "../u4_a2dp/main"
                    PRIV_REQUIRES fatfs sdmmc esp_driver_sdmmc esp_driver_jpeg esp_partition
                                  app_update esp_app_format esp_bootloader_format bootloader_support
                                  esp_serial_slave_link
                                  esp_lcd esp_lcd_touch_cst820
                                  esp_hw_support esp_timer driver esp_mm
                                  esp_driver_cam esp_driver_isp esp_driver_ppa
                                  esp_cam_sensor
                                  esp_lvgl_port
                                  usb_device_uac tinyusb
                                  esp_audio_codec spiffs nvs_flash esp_adc esp_driver_i2s)

# Font assets are packaged into a separate read-only-at-runtime SPIFFS image.
# The image is flashed by `idf.py flash` together with the application.
spiffs_create_partition_image(fontfs "${CMAKE_CURRENT_LIST_DIR}/../font" FLASH_IN_PROJECT)
