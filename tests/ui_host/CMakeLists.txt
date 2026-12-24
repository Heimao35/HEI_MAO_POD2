cmake_minimum_required(VERSION 3.16)
project(player_ui_regressions C)
set(CMAKE_C_STANDARD 11)
get_filename_component(REPO "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(LVGL "${REPO}/managed_components/lvgl__lvgl")
if(NOT EXISTS "${LVGL}/src/lvgl.h")
  message(FATAL_ERROR "Run the ESP-IDF configure first to fetch the pinned LVGL dependency")
endif()
file(GLOB_RECURSE LVGL_C "${LVGL}/src/*.c")
add_library(lvgl_host STATIC ${LVGL_C})
target_include_directories(lvgl_host PUBLIC "${LVGL}" "${CMAKE_CURRENT_LIST_DIR}")
target_compile_definitions(lvgl_host PUBLIC LV_KCONFIG_IGNORE LV_CONF_INCLUDE_SIMPLE)
add_executable(player_ui_tests test_player.c)
target_include_directories(player_ui_tests PRIVATE stubs ../media_host/stubs "${REPO}/main")
target_link_libraries(player_ui_tests PRIVATE lvgl_host)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(lvgl_host PRIVATE -O1 -ffunction-sections -fdata-sections)
  target_compile_options(player_ui_tests PRIVATE -O1 -ffunction-sections -fdata-sections)
  target_link_options(player_ui_tests PRIVATE -Wl,--gc-sections -static-libgcc)
  if(NOT WIN32)
    target_link_libraries(player_ui_tests PRIVATE m)
  endif()
endif()
enable_testing()
add_test(NAME player_ui COMMAND player_ui_tests)

# 模式切换栏：七个按钮的顺序/尺寸（可插拔拍照入口固定最后）、USB 声卡/时钟/拍照入口、矢量图标结构。
add_executable(mode_panel_tests test_mode_panel.c)
target_include_directories(mode_panel_tests PRIVATE stubs ../media_host/stubs "${REPO}/main" "${REPO}/main/ui")
target_link_libraries(mode_panel_tests PRIVATE lvgl_host)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(mode_panel_tests PRIVATE -O1 -Wall -Wextra -Wno-unused-variable -ffunction-sections -fdata-sections)
  target_link_options(mode_panel_tests PRIVATE -Wl,--gc-sections -static-libgcc)
endif()
add_test(NAME mode_panel COMMAND mode_panel_tests)

# USB 声卡页面：壁纸透明背景、全宽控制台、点击切换显隐（220ms 淡入淡出）。
add_executable(usb_audio_page_tests test_usb_audio_page.c)
target_include_directories(usb_audio_page_tests PRIVATE stubs ../media_host/stubs "${REPO}/main" "${REPO}/main/ui")
target_link_libraries(usb_audio_page_tests PRIVATE lvgl_host)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(usb_audio_page_tests PRIVATE -O1 -Wall -Wextra -Wno-unused-variable -ffunction-sections -fdata-sections)
  target_link_options(usb_audio_page_tests PRIVATE -Wl,--gc-sections -static-libgcc)
endif()
add_test(NAME usb_audio_page COMMAND usb_audio_page_tests)

# DSH 监控页面：深色不透明背景、标题/状态/底部停止键、审批弹窗位置与按钮。
add_executable(dsh_monitor_tests test_dsh_monitor.c)
target_include_directories(dsh_monitor_tests PRIVATE stubs ../media_host/stubs "${REPO}/main" "${REPO}/main/ui")
target_link_libraries(dsh_monitor_tests PRIVATE lvgl_host)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(dsh_monitor_tests PRIVATE -O1 -Wall -Wextra -Wno-unused-variable -ffunction-sections -fdata-sections)
  target_link_options(dsh_monitor_tests PRIVATE -Wl,--gc-sections -static-libgcc)
endif()
add_test(NAME dsh_monitor COMMAND dsh_monitor_tests)

# Video page object ordering, preview descriptors, canvas handoff and lifecycle
# with a simulated backend; no SD/JPEG/audio device is touched.
add_executable(video_ui_tests test_video_ui.c)
target_include_directories(video_ui_tests PRIVATE stubs ../media_host/stubs "${REPO}/main")
target_link_libraries(video_ui_tests PRIVATE lvgl_host)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(video_ui_tests PRIVATE -O1 -Wall -Wextra -Wno-unused-variable -ffunction-sections -fdata-sections)
  target_link_options(video_ui_tests PRIVATE -Wl,--gc-sections -static-libgcc)
endif()
add_test(NAME video_ui COMMAND video_ui_tests)

# Image viewer home/overview/fullscreen layout and gestures with a stub
# backend; verifies the fixed 32-slot virtualization and status-bar handoff.
add_executable(image_viewer_tests test_image_viewer.c)
target_include_directories(image_viewer_tests PRIVATE stubs ../media_host/stubs "${REPO}/main")
target_link_libraries(image_viewer_tests PRIVATE lvgl_host)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(image_viewer_tests PRIVATE -O1 -Wall -Wextra -Wno-unused-variable -ffunction-sections -fdata-sections)
  target_link_options(image_viewer_tests PRIVATE -Wl,--gc-sections -static-libgcc)
endif()
add_test(NAME image_viewer COMMAND image_viewer_tests)

# Disposable thumbnail cache: direct-mapped slot files, source size/mtime
# binding, dimension checks and pixel CRC over a RAM SD-lock double.
add_executable(thumb_cache_tests test_thumb_cache.c)
target_include_directories(thumb_cache_tests PRIVATE stubs ../media_host/stubs ../animation_host/stubs "${REPO}/main")
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(thumb_cache_tests PRIVATE -O1 -Wall -Wextra -Wno-unused-variable)
  target_link_options(thumb_cache_tests PRIVATE -static-libgcc)
endif()
add_test(NAME thumb_cache COMMAND thumb_cache_tests)

# Ebook home card, horizontal library, reader controls and page-turn
# animation with a RAM backend double; no SD/JPEG/TXT.
add_executable(ebook_tests test_ebook.c)
target_include_directories(ebook_tests PRIVATE stubs ../media_host/stubs "${REPO}/main")
target_link_libraries(ebook_tests PRIVATE lvgl_host)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(ebook_tests PRIVATE -O1 -Wall -Wextra -Wno-unused-variable)
  target_link_options(ebook_tests PRIVATE -Wl,--gc-sections -static-libgcc)
endif()
add_test(NAME ebook COMMAND ebook_tests)

# “锁屏和壁纸”子页 + 壁纸选择页：卡片/开关、四列网格、全屏确认/取消、
# 右滑返回以及 image_viewer 回调交接；SD/Flash/JPEG 全部使用替身。
add_executable(lock_wallpaper_tests test_lock_wallpaper.c
    ${REPO}/main/ui/ui_lock_wallpaper_settings.c
    ${REPO}/main/ui/ui_wallpaper_picker.c)
target_include_directories(lock_wallpaper_tests PRIVATE
    ../screen_host/stubs stubs ../media_host/stubs "${REPO}/main" "${REPO}/main/ui")
target_link_libraries(lock_wallpaper_tests PRIVATE lvgl_host)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(lock_wallpaper_tests PRIVATE -O1 -Wall -Wextra -Wno-unused-variable -ffunction-sections -fdata-sections)
  target_link_options(lock_wallpaper_tests PRIVATE -Wl,--gc-sections -static-libgcc)
endif()
add_test(NAME lock_wallpaper COMMAND lock_wallpaper_tests)

# 壁纸 Flash 双槽存储：首次/第二次保存、CRC 回退、写中断保留旧槽，
# 以及 front/back PSRAM 复用；用 NOR 语义的 RAM 分区替身。
add_executable(wallpaper_tests test_wallpaper.c)
target_include_directories(wallpaper_tests PRIVATE
    stubs ../animation_host/stubs ../media_host/stubs "${REPO}/main")
target_link_libraries(wallpaper_tests PRIVATE lvgl_host)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(wallpaper_tests PRIVATE -O1 -Wall -Wextra -ffunction-sections -fdata-sections)
  target_link_options(wallpaper_tests PRIVATE -Wl,--gc-sections -static-libgcc)
endif()
add_test(NAME wallpaper COMMAND wallpaper_tests)

# Chunked bulk reads: take/release the SD lock between 64 KiB blocks so the
# audio worker can refill PCM, detach during a read, and pending-handle close.
add_executable(sd_bulk_read_tests test_sd_bulk_read.c)
target_include_directories(sd_bulk_read_tests PRIVATE stubs ../media_host/stubs "${REPO}/main")
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(sd_bulk_read_tests PRIVATE -O1 -Wall -Wextra)
  target_link_options(sd_bulk_read_tests PRIVATE -static-libgcc)
endif()
add_test(NAME sd_bulk_read COMMAND sd_bulk_read_tests)

# Real 460x460 MJPEG fixture: streaming parser, seek and thumbnail window.
add_executable(video_mjpeg_tests test_video_mjpeg.c)
# stubs/ff.h keeps the real parser test on stdio while production uses FatFs.
target_include_directories(video_mjpeg_tests PRIVATE stubs ../media_host/stubs "${REPO}/main")
target_compile_definitions(video_mjpeg_tests PRIVATE
  VIDEO_FIXTURE="${CMAKE_CURRENT_LIST_DIR}/fixtures/animation/baseline-460.mjpeg")
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(video_mjpeg_tests PRIVATE -O1 -Wall -Wextra -Wno-unused-variable)
endif()
add_test(NAME video_mjpeg COMMAND video_mjpeg_tests)

# Real RIFF/WAVE parsing (PCM 16/24/32, mono/stereo) over a stdio-backed
# FatFs double; production reads the sidecar track directly through FatFs.
add_executable(video_wav_tests test_video_wav.c)
target_include_directories(video_wav_tests PRIVATE stubs ../media_host/stubs "${REPO}/main")
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(video_wav_tests PRIVATE -O1 -Wall -Wextra -Wno-unused-variable)
endif()
add_test(NAME video_wav COMMAND video_wav_tests)

# Optional .vix frame index: header validation, size binding and lookups.
add_executable(video_seek_index_tests test_video_seek_index.c)
target_include_directories(video_seek_index_tests PRIVATE ../media_host/stubs "${REPO}/main")
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(video_seek_index_tests PRIVATE -O1 -Wall -Wextra -Wno-unused-variable)
endif()
add_test(NAME video_seek_index COMMAND video_seek_index_tests)

# Exercise production media scheduling separately from the LVGL object tests.
add_executable(player_adapter_tests test_adapter.c ../media_host/support.c)
target_include_directories(player_adapter_tests PRIVATE stubs ../media_host/stubs ../screen_host/stubs "${REPO}/main")
target_link_libraries(player_adapter_tests PRIVATE lvgl_host)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(player_adapter_tests PRIVATE -O1 -Wall -Wextra -Wno-unused-variable -Wno-unused-but-set-variable -Wno-missing-braces -Wno-missing-field-initializers -ffunction-sections -fdata-sections)
  target_link_options(player_adapter_tests PRIVATE -Wl,--gc-sections -static-libgcc)
endif()
add_test(NAME player_adapter COMMAND player_adapter_tests)

# Test the actual bounded background generation independently of UI rendering.
add_executable(player_background_tests test_background.c ../media_host/support.c)
target_include_directories(player_background_tests PRIVATE ../media_host/stubs "${REPO}/main")
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(player_background_tests PRIVATE -O2 -Wall -Wextra -ffunction-sections -fdata-sections)
  target_link_options(player_background_tests PRIVATE -Wl,--gc-sections -static-libgcc)
endif()
add_test(NAME player_background COMMAND player_background_tests)

# PMIC register/IRQ simulation plus the production LVGL status bar.
add_executable(power_monitor_tests test_power.c)
target_include_directories(power_monitor_tests PRIVATE ../power_host/stubs stubs ../media_host/stubs "${REPO}/main")
target_link_libraries(power_monitor_tests PRIVATE lvgl_host)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(power_monitor_tests PRIVATE -O1 -Wall -Wextra -Wno-unused-variable -ffunction-sections -fdata-sections)
  target_link_options(power_monitor_tests PRIVATE -Wl,--gc-sections -static-libgcc)
  if(NOT WIN32)
    target_link_libraries(power_monitor_tests PRIVATE m)
  endif()
endif()
add_test(NAME power_monitor COMMAND power_monitor_tests)

# Real screen-power transitions and LVGL inactivity with board hardware doubles.
add_executable(screen_power_tests test_screen_power.c)
target_include_directories(screen_power_tests PRIVATE ../screen_host/stubs ../power_host/stubs stubs ../media_host/stubs "${REPO}/main")
target_link_libraries(screen_power_tests PRIVATE lvgl_host)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(screen_power_tests PRIVATE -O1 -Wall -Wextra -Wno-unused-variable -ffunction-sections -fdata-sections)
  target_link_options(screen_power_tests PRIVATE -Wl,--gc-sections -static-libgcc)
  if(NOT WIN32)
    target_link_libraries(screen_power_tests PRIVATE m)
  endif()
endif()
add_test(NAME screen_power COMMAND screen_power_tests)

# Production lock page plus deterministic MJPEG generation/cancellation tests.
add_executable(lockscreen_tests test_lockscreen.c)
target_include_directories(lockscreen_tests PRIVATE ../lock_host/stubs stubs ../media_host/stubs "${REPO}/main")
target_link_libraries(lockscreen_tests PRIVATE lvgl_host)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(lockscreen_tests PRIVATE -O1 -Wall -Wextra -Wno-unused-variable -ffunction-sections -fdata-sections)
  target_link_options(lockscreen_tests PRIVATE -Wl,--gc-sections -static-libgcc)
  if(NOT WIN32)
    target_link_libraries(lockscreen_tests PRIVATE m)
  endif()
endif()
add_test(NAME lockscreen COMMAND lockscreen_tests)

# Production DPI wake extension with residual FIFO and delayed physical VSYNC.
add_executable(display_sleep_tests test_display_sleep.c)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(display_sleep_tests PRIVATE -O1 -Wall -Wextra)
  target_link_options(display_sleep_tests PRIVATE -static-libgcc)
endif()
add_test(NAME display_sleep COMMAND display_sleep_tests)

# Production non-modal volume panel and physical GPIO key state machine.
add_executable(volume_tests test_volume.c)
target_include_directories(volume_tests PRIVATE ../key_host/stubs ../screen_host/stubs ../power_host/stubs stubs ../media_host/stubs "${REPO}/main")
target_link_libraries(volume_tests PRIVATE lvgl_host)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(volume_tests PRIVATE -O1 -Wall -Wextra -ffunction-sections -fdata-sections)
  target_link_options(volume_tests PRIVATE -Wl,--gc-sections -static-libgcc)
  if(NOT WIN32)
    target_link_libraries(volume_tests PRIVATE m)
  endif()
endif()
add_test(NAME volume COMMAND volume_tests)

# Actual persistent settings codec and power/dialog state machine; hardware doubles only.
foreach(name settings system_power)
  add_executable(${name}_tests test_${name}.c)
  target_include_directories(${name}_tests PRIVATE ../system_host/stubs ../screen_host/stubs ../power_host/stubs stubs ../media_host/stubs "${REPO}/main")
  target_link_libraries(${name}_tests PRIVATE lvgl_host)
  if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(${name}_tests PRIVATE -O1 -Wall -Wextra -Wno-unused-variable -ffunction-sections -fdata-sections)
    target_link_options(${name}_tests PRIVATE -Wl,--gc-sections -static-libgcc)
  endif()
  add_test(NAME ${name} COMMAND ${name}_tests)
endforeach()

# Production ALS sampler/linear ramp with a host ADC substitute.
add_executable(ambient_light_tests test_ambient_light.c)
target_include_directories(ambient_light_tests PRIVATE ../ambient_host/stubs ../media_host/stubs "${REPO}/main")
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(ambient_light_tests PRIVATE -O1 -Wall -Wextra -Wno-unused-variable)
  target_link_options(ambient_light_tests PRIVATE -static-libgcc)
endif()
add_test(NAME ambient_light COMMAND ambient_light_tests)

# Real PCM packing/ring/DMA accounting and DAC register sequences with hardware doubles.
add_executable(audio_pcm_tests test_audio_pcm.c "${REPO}/main/audio_pcm.c")
add_executable(cs43131_tests test_cs43131.c)
foreach(name audio_pcm cs43131)
  target_include_directories(${name}_tests PRIVATE ../audio_host/stubs ../media_host/stubs "${REPO}/main")
  if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(${name}_tests PRIVATE -O1 -Wall -Wextra)
    target_link_options(${name}_tests PRIVATE -static-libgcc)
  endif()
  add_test(NAME ${name} COMMAND ${name}_tests)
endforeach()

# Real RIFF/WAVE music probe: PCM 16/24/32, mono/stereo, odd chunks,
# zero/oversized data lengths and unsupported formats.
add_executable(audio_wav_tests test_audio_wav.c)
target_include_directories(audio_wav_tests PRIVATE ../audio_host/stubs ../media_host/stubs "${REPO}/main")
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(audio_wav_tests PRIVATE -O1 -Wall -Wextra)
  target_link_options(audio_wav_tests PRIVATE -static-libgcc)
endif()
add_test(NAME audio_wav COMMAND audio_wav_tests)

add_executable(audio_output_tests test_audio_output.c "${REPO}/main/audio_pcm.c")
target_include_directories(audio_output_tests PRIVATE ../audio_host/stubs stubs ../media_host/stubs
  "${REPO}/main" "${REPO}/managed_components/espressif__esp_audio_codec/include"
  "${REPO}/managed_components/espressif__esp_audio_codec/include/simple_dec"
  "${REPO}/managed_components/espressif__esp_audio_codec/include/decoder"
  "${REPO}/managed_components/espressif__esp_audio_codec/include/decoder/impl")
target_link_libraries(audio_output_tests PRIVATE lvgl_host)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(audio_output_tests PRIVATE -O1 -Wall -Wextra)
  target_link_options(audio_output_tests PRIVATE -static-libgcc)
endif()
add_test(NAME audio_output COMMAND audio_output_tests)

# Actual minimp3 backend: real frame streams compared against independently decoded PCM.
add_executable(audio_mp3_tests test_audio_mp3.c)
target_include_directories(audio_mp3_tests PRIVATE ../audio_host/stubs ../media_host/stubs
  "${REPO}/main" "${REPO}/managed_components/espressif__esp_audio_codec/include"
  "${REPO}/managed_components/espressif__esp_audio_codec/include/decoder"
  "${REPO}/managed_components/espressif__esp_audio_codec/include/decoder/impl")
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(audio_mp3_tests PRIVATE -O1 -Wall -Wextra)
  target_link_options(audio_mp3_tests PRIVATE -static-libgcc)
endif()
target_compile_definitions(audio_mp3_tests PRIVATE MP3_FIXTURE_DIR="${CMAKE_CURRENT_LIST_DIR}/fixtures/mp3")
if(NOT MSVC)
  target_link_libraries(audio_mp3_tests PRIVATE m)
endif()
add_test(NAME audio_mp3 COMMAND audio_mp3_tests)

# Reuse the real LVGL/player suite with the firmware PSRAM allocator. The
# executable supplies ALL memory core symbols so CLIB's archive object is unused.
add_executable(ui_memory_tests test_ui_memory.c)
target_include_directories(ui_memory_tests PRIVATE ../memory_host/stubs stubs ../media_host/stubs "${REPO}/main")
target_compile_definitions(ui_memory_tests PRIVATE LV_USE_STDLIB_MALLOC=255)
target_link_libraries(ui_memory_tests PRIVATE lvgl_host)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(ui_memory_tests PRIVATE -O1 -Wall -Wextra -ffunction-sections -fdata-sections)
  target_link_options(ui_memory_tests PRIVATE -Wl,--gc-sections -static-libgcc)
  if(NOT WIN32)
    target_link_libraries(ui_memory_tests PRIVATE m)
  endif()
endif()
add_test(NAME ui_memory COMMAND ui_memory_tests)

# Firmware configure generates this from the pinned SDK function, not a test copy.
if(EXISTS "${REPO}/build/player_jpeg/jpeg_delete_under_test.inc")
  add_executable(jpeg_cleanup_tests test_jpeg_cleanup.c)
  target_compile_definitions(jpeg_cleanup_tests PRIVATE
    JPEG_DELETE_UNDER_TEST="${REPO}/build/player_jpeg/jpeg_delete_under_test.inc")
  if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(jpeg_cleanup_tests PRIVATE -O1 -Wall -Wextra)
    target_link_options(jpeg_cleanup_tests PRIVATE -static-libgcc)
  endif()
  add_test(NAME jpeg_cleanup COMMAND jpeg_cleanup_tests)
endif()

# Actual two-slot animation persistence and parser with NOR Flash/SD substitutes.
add_executable(lock_animation_tests test_lock_animation.c)
target_compile_definitions(lock_animation_tests PRIVATE ANIMATION_FIXTURE_DIR="${CMAKE_CURRENT_LIST_DIR}/fixtures/animation")
target_include_directories(lock_animation_tests PRIVATE ../animation_host/stubs ../media_host/stubs "${REPO}/main")
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(lock_animation_tests PRIVATE -O1 -Wall -Wextra)
  target_link_options(lock_animation_tests PRIVATE -static-libgcc)
endif()
add_test(NAME lock_animation COMMAND lock_animation_tests)

# Render the prompt before slow font loading and retain normal pages on teardown.
add_executable(boot_tests test_boot.c)
target_include_directories(boot_tests PRIVATE stubs ../media_host/stubs "${REPO}/main")
target_link_libraries(boot_tests PRIVATE lvgl_host)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(boot_tests PRIVATE -O1 -Wall -Wextra)
  target_link_options(boot_tests PRIVATE -static-libgcc)
endif()
add_test(NAME boot COMMAND boot_tests)

# PCF85063TP BCD/OS/write-failure model and real LVGL clock rollers/navigation.
add_executable(clock_tests test_clock.c)
target_include_directories(clock_tests PRIVATE ../power_host/stubs stubs ../media_host/stubs "${REPO}/main")
target_link_libraries(clock_tests PRIVATE lvgl_host)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(clock_tests PRIVATE -O1 -Wall -Wextra -Wno-unused-variable -ffunction-sections -fdata-sections)
  target_link_options(clock_tests PRIVATE -Wl,--gc-sections -static-libgcc)
  if(NOT WIN32)
    target_link_libraries(clock_tests PRIVATE m)
  endif()
endif()
add_test(NAME clock COMMAND clock_tests)

# Motion-settings page: large switches, slide/back behavior, RAM-only state.
add_executable(motion_tests test_motion.c)
target_include_directories(motion_tests PRIVATE stubs ../media_host/stubs "${REPO}/main")
target_link_libraries(motion_tests PRIVATE lvgl_host)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(motion_tests PRIVATE -O1 -Wall -Wextra)
  target_link_options(motion_tests PRIVATE -static-libgcc)
endif()
add_test(NAME motion COMMAND motion_tests)

# Bluetooth settings subpage: power switch, scan-result rows, 18px names and
# backend-confirmed status against a RAM facade double; no SDIO/Bluetooth.
add_executable(bluetooth_tests test_bluetooth.c)
target_include_directories(bluetooth_tests PRIVATE stubs ../media_host/stubs "${REPO}/main")
target_link_libraries(bluetooth_tests PRIVATE lvgl_host)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(bluetooth_tests PRIVATE -O1 -Wall -Wextra -Wno-unused-variable)
  target_link_options(bluetooth_tests PRIVATE -static-libgcc)
endif()
add_test(NAME bluetooth COMMAND bluetooth_tests)

# Settings grid Bluetooth entry: short click toggles power, long press opens
# the subpage and must suppress the CLICKED emitted on release.
add_executable(settings_bt_tests test_settings_bt.c "${REPO}/main/ui/ui_settings.c")
target_include_directories(settings_bt_tests PRIVATE stubs ../media_host/stubs "${REPO}/main")
target_link_libraries(settings_bt_tests PRIVATE lvgl_host)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(settings_bt_tests PRIVATE -O1 -Wall -Wextra -Wno-unused-variable)
  target_link_options(settings_bt_tests PRIVATE -static-libgcc)
endif()
add_test(NAME settings_bt COMMAND settings_bt_tests)

# Bluetooth facade state machine: user intent, link-ready auto-connect, scan
# cache, pairing RAM and error fallback. Transport and mutex are doubles.
add_executable(bt_audio_tests test_bt_audio.c)
target_include_directories(bt_audio_tests PRIVATE stubs ../media_host/stubs
                           "${REPO}/main" "${REPO}/u4_a2dp/main")
target_link_libraries(bt_audio_tests PRIVATE lvgl_host)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(bt_audio_tests PRIVATE -O1 -Wall -Wextra -Wno-unused-variable)
  target_link_options(bt_audio_tests PRIVATE -static-libgcc)
endif()
add_test(NAME bt_audio COMMAND bt_audio_tests)

# Bluetooth PCM stream: 16/24/32-bit conversion, mono duplication, linear
# 44.1/48 kHz resampling, bounded ring and target-rate flush.
add_executable(bt_stream_tests test_bt_stream.c)
target_include_directories(bt_stream_tests PRIVATE ../audio_host/stubs ../media_host/stubs
                           "${REPO}/main")
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(bt_stream_tests PRIVATE -O1 -Wall -Wextra -Wno-unused-variable)
  target_link_options(bt_stream_tests PRIVATE -static-libgcc)
endif()
add_test(NAME bt_stream COMMAND bt_stream_tests)

# Real Bosch SensorAPI + production adapter against paged BMI270 hardware doubles.
add_executable(motion_sensor_tests test_motion_sensor.c
    "${REPO}/main/third_party/bmi270/bmi2.c"
    "${REPO}/main/third_party/bmi270/bmi270.c")
target_include_directories(motion_sensor_tests PRIVATE ../power_host/stubs ../screen_host/stubs stubs ../media_host/stubs "${REPO}/main")
target_link_libraries(motion_sensor_tests PRIVATE lvgl_host)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(motion_sensor_tests PRIVATE -O1 -Wall -Wextra -ffunction-sections -fdata-sections)
  target_link_options(motion_sensor_tests PRIVATE -Wl,--gc-sections -static-libgcc)
  if(NOT WIN32)
    target_link_libraries(motion_sensor_tests PRIVATE m)
  endif()
endif()
add_test(NAME motion_sensor COMMAND motion_sensor_tests)
