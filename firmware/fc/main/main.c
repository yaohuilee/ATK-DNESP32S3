#include "keyboard.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "usb/usb_host.h"

#ifdef FC_TEST_GAMES
#include <string.h>
#include "board_io.h"
#include "driver/uart.h"
#include "display.h"
#include "fc_game.h"
#include "fc_roms.h"
#include "fc_saves.h"
#include "fc_state.h"
#include "headphones.h"
#include "menu.h"

static void device_controls(uint32_t pressed)
{
    if (pressed & PAD_VOLUME_DOWN) headphones_adjust(-5);
    if (pressed & PAD_VOLUME_UP) headphones_adjust(5);
    if (pressed & PAD_DIM) display_brightness_adjust(-1);
    if (pressed & PAD_BRIGHTEN) display_brightness_adjust(1);
    if (pressed & PAD_SPEAKER_DOWN) speaker_adjust(-1);
    if (pressed & PAD_SPEAKER_UP) speaker_adjust(1);
    if (pressed & PAD_SPEAKER_MUTE) speaker_toggle_mute();
    if ((pressed & PAD_AUDIO_TEST) && !fc_game_busy()) {
        const esp_err_t err = headphones_test_tone();
        if (err != ESP_OK) ESP_LOGW("FC_TEST", "Audio tone test: %s", esp_err_to_name(err));
    }
    if ((pressed & PAD_AUDIO_REFERENCE) && !fc_game_busy()) {
        const esp_err_t err = headphones_test_reference();
        if (err != ESP_OK) ESP_LOGW("FC_TEST", "Reference audio test: %s", esp_err_to_name(err));
    }
}

static bool launch_id(const char *id, unsigned *selected)
{
    if (fc_game_busy()) return false;
    for (unsigned index = 0; index < fc_rom_count(); ++index) {
        fc_rom_info_t info;
        if (fc_rom_info(index, &info) == ESP_OK && info.supported && strcmp(info.id, id) == 0) {
            *selected = index;
            fc_game_open(index, false);
            return true;
        }
    }
    return false;
}

static void command(const char *line, unsigned *selected)
{
    if (strcmp(line, "contra") == 0 || strcmp(line, "mario") == 0) {
        if (!launch_id(line, selected)) ESP_LOGW("FC_TEST", "Game %s is not available", line);
    } else if (strncmp(line, "run ", sizeof("run ") - 1) == 0) {
        const char *id = line + sizeof("run ") - 1;
        if (!launch_id(id, selected)) ESP_LOGW("FC_TEST", "Game %s is not available", id);
    } else if (strcmp(line, "start") == 0) {
        ESP_LOGI("FC_TEST", "UART test START pulse");
        fc_game_test_start();
    } else if (strcmp(line, "a") == 0) {
        fc_game_test_a();
    } else if (strcmp(line, "stop") == 0) {
        fc_game_close();
    } else if (strcmp(line, "exit-write") == 0 && fc_game_paused()) {
        fc_game_exit(true);
    } else if (strcmp(line, "pause") == 0) {
        fc_game_pause();
    } else if (strcmp(line, "resume") == 0 || strcmp(line, "reset") == 0) {
        fc_game_resume(strcmp(line, "reset") == 0);
    } else if (strcmp(line, "state-load") == 0) {
        fc_game_request_state(FC_STATE_LOAD);
    } else if (strcmp(line, "state-overwrite") == 0 ||
               (strcmp(line, "state-save") == 0 && fc_game_state_slot() == FC_SLOT_EMPTY)) {
        fc_game_request_state(FC_STATE_SAVE);
    } else if (strcmp(line, "vol-") == 0) {
        device_controls(PAD_VOLUME_DOWN);
    } else if (strcmp(line, "vol+") == 0) {
        device_controls(PAD_VOLUME_UP);
    } else if (strcmp(line, "brightness-") == 0) {
        device_controls(PAD_DIM);
    } else if (strcmp(line, "brightness+") == 0) {
        device_controls(PAD_BRIGHTEN);
    } else if (strcmp(line, "speaker-") == 0) {
        device_controls(PAD_SPEAKER_DOWN);
    } else if (strcmp(line, "speaker+") == 0) {
        device_controls(PAD_SPEAKER_UP);
    } else if (strcmp(line, "speaker-mute") == 0) {
        device_controls(PAD_SPEAKER_MUTE);
    } else if (strcmp(line, "audio-test") == 0) {
        device_controls(PAD_AUDIO_TEST);
    } else if (strcmp(line, "audio-ref") == 0) {
        device_controls(PAD_AUDIO_REFERENCE);
    }
}

static void game_controls(void)
{
    ESP_ERROR_CHECK(board_io_init());
    ESP_ERROR_CHECK(display_init());
    ESP_ERROR_CHECK(headphones_init());
    ESP_ERROR_CHECK(menu_init());
    const esp_err_t catalog = fc_rom_catalog_init();
    if (catalog != ESP_OK) ESP_LOGW("FC_TEST", "Game library: %s", esp_err_to_name(catalog));
    const esp_err_t saves = fc_saves_init();
    if (saves != ESP_OK) ESP_LOGW("FC_TEST", "Cartridge saves: %s", esp_err_to_name(saves));
    const esp_err_t states = fc_states_init();
    if (states != ESP_OK) ESP_LOGW("FC_TEST", "Instant save storage: %s", esp_err_to_name(states));
    fc_game_init();
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0, 256, 0, 0, NULL, 0));
    const unsigned count = fc_rom_count();
    ESP_LOGI("FC_TEST", "Ready: USB keyboard menu with %u games; UART run <id>/start/stop", count);
    char line[sizeof("run ") - 1 + FC_ROM_ID_BYTES];
    size_t length = 0;
    unsigned selected = 0;
    bool dirty = true, keyboard_present = keyboard_connected();
    bool help_open = false;
    bool pause_drawn = false, confirming = false, replace_save = false;
    bool delete_confirm = false;
    fc_pause_item_t pause_item = FC_PAUSE_RESUME;
    fc_exit_item_t exit_item = FC_EXIT_RETRY;
    fc_state_notice_t shown_state_notice = FC_STATE_IDLE;
    unsigned shown_brightness = 0;
    speaker_state_t shown_speaker = {0};
    for (;;) {
        uint8_t byte;
        if (uart_read_bytes(UART_NUM_0, &byte, 1, pdMS_TO_TICKS(10)) == 1) {
            if (byte == '\n' || byte == '\r') {
                line[length] = '\0';
                command(line, &selected);
                length = 0;
            } else if (length < sizeof(line) - 1) {
                line[length++] = (char)byte;
            }
        }
        const uint32_t pressed = keyboard_take_pressed();
        device_controls(pressed);
        if (fc_game_busy()) {
            help_open = false;
            dirty = true;
            if (!fc_game_paused()) {
                if (pressed & PAD_ESCAPE) fc_game_pause();
                pause_drawn = false;
                confirming = false;
                replace_save = false;
                delete_confirm = false;
                pause_item = FC_PAUSE_RESUME;
                continue;
            }
            const fc_pause_item_t previous = pause_item;
            const bool was_confirming = confirming;
            const bool was_replacing = replace_save;
            const bool was_deleting = delete_confirm;
            const fc_state_notice_t starting_notice = fc_game_state_notice();
            if (starting_notice == FC_STATE_EXIT_FAILED && shown_state_notice != FC_STATE_EXIT_FAILED) {
                exit_item = FC_EXIT_RETRY;
            }
            const fc_exit_item_t previous_exit = exit_item;
            if (starting_notice == FC_STATE_EXIT_FAILED) {
                if ((pressed & PAD_UP) && exit_item > FC_EXIT_RETRY) --exit_item;
                if ((pressed & PAD_DOWN) && exit_item < FC_EXIT_DISCARD) ++exit_item;
                if ((pressed & PAD_ESCAPE) || ((pressed & PAD_START) && exit_item == FC_EXIT_RETURN)) {
                    fc_game_dismiss_exit_failure();
                    confirming = false;
                    pause_item = FC_PAUSE_RESUME;
                } else if ((pressed & PAD_START) && exit_item == FC_EXIT_RETRY) {
                    fc_game_exit(true);
                } else if ((pressed & PAD_START) && exit_item == FC_EXIT_DISCARD) {
                    fc_game_discard_and_exit();
                }
            } else if (fc_game_operation_pending()) {
                // Ignore pause actions while the emulator owns the current storage operation.
            } else if (delete_confirm) {
                if (pressed & (PAD_ESCAPE | PAD_START)) {
                    delete_confirm = false;
                    if (!(pressed & PAD_ESCAPE)) fc_game_request_state(FC_STATE_DELETE);
                }
            } else if (pressed & PAD_ESCAPE) {
                if (confirming) confirming = false;
                else fc_game_resume(false);
            } else if ((pressed & PAD_DELETE) && !confirming &&
                       (pause_item == FC_PAUSE_SAVE || pause_item == FC_PAUSE_LOAD) &&
                       fc_game_state_supported() && fc_game_state_slot() != FC_SLOT_EMPTY &&
                       fc_game_state_slot() != FC_SLOT_UNKNOWN) {
                delete_confirm = true;
            } else if (pressed & PAD_START) {
                if (pause_item == FC_PAUSE_RESUME) fc_game_resume(false);
                if (pause_item == FC_PAUSE_EXIT) {
                    if (confirming) fc_game_exit(replace_save);
                    else if (fc_game_protects_cartridge_save()) {
                        confirming = true;
                        replace_save = false;
                    } else {
                        fc_game_close();
                    }
                }
                if (pause_item == FC_PAUSE_RESET) {
                    if (confirming) fc_game_resume(true);
                    else confirming = true;
                }
                if (pause_item == FC_PAUSE_SAVE && fc_game_state_supported()) {
                    if (confirming || fc_game_state_slot() == FC_SLOT_EMPTY) {
                        confirming = false;
                        fc_game_request_state(FC_STATE_SAVE);
                    } else {
                        confirming = true;
                    }
                }
                if (pause_item == FC_PAUSE_LOAD) fc_game_request_state(FC_STATE_LOAD);
            } else if (confirming && pause_item == FC_PAUSE_EXIT) {
                if (pressed & PAD_LEFT) replace_save = false;
                if (pressed & PAD_RIGHT) replace_save = true;
            } else if (!confirming) {
                if ((pressed & PAD_UP) && pause_item > FC_PAUSE_RESUME) --pause_item;
                if ((pressed & PAD_DOWN) && pause_item < FC_PAUSE_EXIT) ++pause_item;
            }
            const fc_state_notice_t notice = fc_game_state_notice();
            const unsigned brightness = display_brightness_level();
            if (!pause_drawn || previous != pause_item || was_confirming != confirming ||
                    was_replacing != replace_save || was_deleting != delete_confirm || previous_exit != exit_item ||
                    brightness != shown_brightness || notice != shown_state_notice) {
                const esp_err_t err = menu_draw_pause(selected, pause_item, confirming, replace_save,
                                                      delete_confirm, exit_item, notice);
                if (err != ESP_OK) ESP_LOGE("FC_TEST", "Pause display: %s", esp_err_to_name(err));
                pause_drawn = true;
                shown_brightness = brightness;
                shown_state_notice = notice;
            }
            continue;
        }
        const unsigned previous_selection = selected;
        if (pressed & PAD_HELP) {
            help_open = !help_open;
            dirty = true;
        } else if (help_open && (pressed & PAD_ESCAPE)) {
            help_open = false;
            dirty = true;
        } else if (!help_open) {
            if (count && (pressed & PAD_UP) && selected > 0) {
                --selected;
            } else if (count && (pressed & PAD_DOWN) && selected + 1 < count) {
                ++selected;
            } else if (count && (pressed & PAD_LEFT)) {
                selected = selected < FC_MENU_PAGE_SIZE ? 0 : selected - FC_MENU_PAGE_SIZE;
            } else if (count && (pressed & PAD_RIGHT)) {
                selected = selected + FC_MENU_PAGE_SIZE < count ? selected + FC_MENU_PAGE_SIZE : count - 1;
            }
            if (count && (pressed & PAD_START)) {
                fc_rom_info_t info;
                if (fc_rom_info(selected, &info) == ESP_OK && info.supported) {
                    fc_game_open(selected, true);
                    dirty = true;
                    continue;
                }
            }
        }
        const bool connected = keyboard_connected();
        const unsigned brightness = display_brightness_level();
        const speaker_state_t speaker = speaker_state();
        const bool speaker_changed = speaker.level != shown_speaker.level || speaker.muted != shown_speaker.muted;
        if (dirty || connected != keyboard_present || selected != previous_selection ||
                brightness != shown_brightness || (!help_open && speaker_changed)) {
            const esp_err_t err = help_open ? menu_draw_help(connected)
                                           : menu_draw(selected, connected, fc_game_failed(), fc_game_save_failed(), speaker);
            if (err != ESP_OK) ESP_LOGE("FC_TEST", "Menu display: %s", esp_err_to_name(err));
            dirty = false;
            keyboard_present = connected;
            shown_brightness = brightness;
            shown_speaker = speaker;
        }
    }
}
#endif

void app_main(void)
{
    keyboard_start();
#ifdef FC_TEST_GAMES
    game_controls();
#else
    for (;;) {
        usb_host_lib_info_t usb = {0};
        usb_host_lib_info(&usb);
        ESP_LOGI("FC_TEST", "USB devices=%d keyboard=%u PSRAM=%u free=%u DMA_free=%u DMA_max=%u",
                 usb.num_devices, keyboard_connected(), (unsigned)esp_psram_get_size(),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA));
        vTaskDelay(pdMS_TO_TICKS(3000));
    }
#endif
}
