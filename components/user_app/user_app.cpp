#include "user_app.h"

#include "board_power_bsp.h"
#include "i2c_bus.h"
#include "touch_bsp.h"
#include "rtc_bsp.h"
#include "sensor_bsp.h"
#include "battery_bsp.h"
#include "storage_bsp.h"
#include "audio_bsp.h"
#include "app_state.h"
#include "settings.h"
#include "ui_pages.h"
#include "usb_link.h"
#include "user_config.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_timer.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static const char *TAG = "user_app";

epaper_driver_display *driver = nullptr;
static board_power_bsp_t board_div(EPD_PWR_PIN, Audio_PWR_PIN, VBAT_PWR_PIN);
static esp_pm_lock_handle_t s_audio_pm = nullptr;

#define REC_CHUNK 8192
#define PLAY_CHUNK 4096
#define BATT_HYSTERESIS 1

/* recording state */
static FILE *s_rec_file;
static uint32_t s_rec_bytes;
static uint32_t s_rec_rate;
static volatile bool s_rec_stop;
static volatile bool s_rec_error;
static volatile bool s_rec_lowbat;
static int s_rec_seq = 1;

/* playback state */
typedef struct {
    char path[320];
    uint32_t bytes;
    uint32_t rate;
    uint32_t offset;
    uint16_t ch;
    bool chime;
} play_req_t;

static FILE *s_play_file;
static play_req_t s_play;         /* owned by player_task while APP_PLAYING */
static play_req_t s_chime_next;   /* chime queued behind a user file */
static bool s_chime_pending;      /* guarded by the app_state lock */
static volatile bool s_play_stop;

/* agent alert */
static esp_timer_handle_t s_led_timer;
static uint8_t s_led_toggles;
static int64_t s_last_alert_ms = INT64_MIN / 2;

static void app_task(void *arg);
static void sensor_task(void *arg);
static void power_task(void *arg);
static void recorder_task(void *arg);
static void player_task(void *arg);

static void led_timer_cb(void *arg)
{
    if (s_led_toggles == 0) {
        gpio_set_level(LED_PIN, !LED_ON_LEVEL);
        esp_timer_stop(s_led_timer);
        return;
    }
    s_led_toggles--;
    gpio_set_level(LED_PIN, (s_led_toggles & 1) ? LED_ON_LEVEL : !LED_ON_LEVEL);
}

static void led_blink3(void)
{
    esp_timer_stop(s_led_timer);
    s_led_toggles = 6;
    esp_timer_start_periodic(s_led_timer, 150 * 1000);
}

static const char *base_name(const char *path)
{
    const char *p = strrchr(path, '/');
    return p ? p + 1 : path;
}

/* --------------------------- audio power ------------------------- */

static esp_err_t audio_power_begin(void)
{
    if (s_audio_pm) {
        esp_pm_lock_acquire(s_audio_pm);
    }
    board_div.POWEER_Audio_ON();
    vTaskDelay(pdMS_TO_TICKS(20));
    esp_err_t err = audio_init();
    if (err != ESP_OK && s_audio_pm) {
        esp_pm_lock_release(s_audio_pm);
    }
    return err;
}

static void audio_power_end(void)
{
    audio_deinit();
    board_div.POWEER_Audio_OFF();
    if (s_audio_pm) {
        esp_pm_lock_release(s_audio_pm);
    }
}

/* ----------------------------- init ----------------------------- */

void user_app_init(void)
{
    /* Drive the latch high before releasing the deep-sleep pad hold, so GPIO17
     * never glitches low (that would cut battery power). */
    board_div.VBAT_POWER_ON();
    rtc_gpio_hold_dis((gpio_num_t)VBAT_PWR_PIN);
    board_div.POWEER_EPD_ON();

    /* ext1 wake leaves the buttons muxed to RTC IO; hand them back to GPIO. */
    rtc_gpio_deinit(BOOT_BUTTON_PIN);
    rtc_gpio_deinit(PWR_BUTTON_PIN);
    gpio_config_t btn = {};
    btn.pin_bit_mask = 1ULL << PWR_BUTTON_PIN;
    btn.mode = GPIO_MODE_INPUT;
    btn.pull_up_en = GPIO_PULLUP_ENABLE;
    btn.pull_down_en = GPIO_PULLDOWN_DISABLE;
    btn.intr_type = GPIO_INTR_DISABLE;
    ESP_ERROR_CHECK(gpio_config(&btn));

    /* DFS only: CPU scales down to 80 MHz when idle. Light sleep stays off
     * because the FT6336 INT is not a wake source (touch would be ignored) and
     * 40 MHz is unsafe with octal PSRAM at 80 MHz. */
    esp_pm_config_t pm_cfg = {};
    pm_cfg.max_freq_mhz = 160;
    pm_cfg.min_freq_mhz = 80;
    pm_cfg.light_sleep_enable = false;
    esp_err_t pm_err = esp_pm_configure(&pm_cfg);
    if (pm_err != ESP_OK) {
        ESP_LOGW(TAG, "esp_pm_configure: %s", esp_err_to_name(pm_err));
    }

    /* Keep light sleep off while the I2S codec is streaming. */
    pm_err = esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "audio", &s_audio_pm);
    if (pm_err != ESP_OK) {
        ESP_LOGW(TAG, "audio pm lock: %s", esp_err_to_name(pm_err));
        s_audio_pm = nullptr;
    }

    settings_init();
    app_state_init();

    gpio_config_t led = {};
    led.pin_bit_mask = 1ULL << LED_PIN;
    led.mode = GPIO_MODE_OUTPUT;
    ESP_ERROR_CHECK(gpio_config(&led));
    gpio_set_level(LED_PIN, !LED_ON_LEVEL);
    esp_timer_create_args_t ta = {};
    ta.callback = led_timer_cb;
    ta.name = "led";
    ESP_ERROR_CHECK(esp_timer_create(&ta, &s_led_timer));

    esp_err_t usb = usb_link_init();
    if (usb != ESP_OK) {
        ESP_LOGW(TAG, "usb_link: %s", esp_err_to_name(usb));
    }

    custom_lcd_spi_t cfg = {};
    cfg.cs = EPD_CS_PIN;
    cfg.dc = EPD_DC_PIN;
    cfg.rst = EPD_RST_PIN;
    cfg.busy = EPD_BUSY_PIN;
    cfg.mosi = EPD_MOSI_PIN;
    cfg.scl = EPD_SCK_PIN;
    cfg.spi_host = EPD_SPI_NUM;
    cfg.buffer_len = 5000;
    driver = new epaper_driver_display(EPD_WIDTH, EPD_HEIGHT, cfg);

    I2cMasterBus *bus = I2cMasterBus::request_instance(ESP32_I2C_SCL_PIN, ESP32_I2C_SDA_PIN, ESP32_I2C_DEV_NUM);
    touch_init(bus, EPD_TP_RST_PIN, EPD_WIDTH, EPD_HEIGHT);
    rtc_dev_init(bus);
    sensor_init(bus);
    battery_init();

    esp_err_t sd = storage_init();

    app_snapshot_t *s = app_state_begin();
    s->rtc_ok = rtc_ok();
    s->sd_ok = (sd == ESP_OK);
    s->sensor_ok = true;
    app_state_commit();

    if (sd != ESP_OK) {
        app_state_set_status("No SD");
    }
}

void user_ui_init(void)
{
    ui_pages_init();
}

/* --------------------------- recorder --------------------------- */

static void start_recording(void)
{
    if (app_state_state() != APP_IDLE) {
        return;
    }
    if (!storage_mounted()) {
        app_state_set_status("No SD");
        return;
    }

    app_settings_t *cfg = settings();
    char path[320];
    struct tm tmv = {};
    struct tm *tmp = nullptr;
    if (rtc_ok()) {
        rtc_datetime_t t = {};
        rtc_get(&t);
        if (t.year > 2024) {
            tmv.tm_year = t.year - 1900;
            tmv.tm_mon = t.month - 1;
            tmv.tm_mday = t.day;
            tmv.tm_hour = t.hour;
            tmv.tm_min = t.min;
            tmv.tm_sec = t.sec;
            tmp = &tmv;
        }
    }
    storage_recording_name(path, sizeof(path), tmp, s_rec_seq);

    storage_lock();
    FILE *f = fopen(path, "wb");
    if (!f && tmp) {
        /* name collision: fall back to a sequence name */
        storage_recording_name(path, sizeof(path), nullptr, s_rec_seq);
        f = fopen(path, "wb");
    }
    if (!f) {
        storage_unlock();
        app_state_set_status("SD error");
        return;
    }
    wav_write_header(f, cfg->sample_rate, 1, 16);
    storage_unlock();

    s_rec_file = f;
    s_rec_bytes = 0;
    s_rec_rate = cfg->sample_rate;
    s_rec_stop = false;
    s_rec_error = false;
    s_rec_lowbat = false;

    app_snapshot_t *s = app_state_begin();
    s->state = APP_RECORDING;
    strncpy(s->rec_name, base_name(path), sizeof(s->rec_name) - 1);
    s->rec_name[sizeof(s->rec_name) - 1] = '\0';
    s->rec_seconds = 0;
    app_state_commit();

    xTaskCreatePinnedToCore(recorder_task, "recorder", 6 * 1024, nullptr, 6, nullptr, 1);
}

static void recorder_task(void *arg)
{
    uint8_t *buf = (uint8_t *)heap_caps_malloc(REC_CHUNK, MALLOC_CAP_SPIRAM);
    if (!buf) {
        app_state_set_status("No memory");
    } else if (audio_power_begin() != ESP_OK) {
        app_state_set_status("Mic error");
        free(buf);
    } else if (audio_record_begin(s_rec_rate, settings()->mic_gain) != ESP_OK) {
        app_state_set_status("Mic error");
        audio_power_end();
        free(buf);
    } else {
        uint32_t since_flush = 0;
        uint32_t flush_interval = s_rec_rate * 2 * 2; /* ~2 s of audio */
        while (!s_rec_stop) {
            if (audio_record_read(buf, REC_CHUNK) != ESP_OK) {
                s_rec_error = true;
                break;
            }
            storage_lock();
            size_t w = fwrite(buf, 1, REC_CHUNK, s_rec_file);
            storage_unlock();
            if (w != REC_CHUNK) {
                s_rec_error = true;
                break;
            }
            s_rec_bytes += REC_CHUNK;
            since_flush += REC_CHUNK;

            if (since_flush >= flush_interval) {
                since_flush = 0;
                storage_lock();
                wav_finalize(s_rec_file, s_rec_bytes);
                storage_unlock();
                if (battery_level() < 10) {
                    s_rec_lowbat = true;
                    break;
                }
            }
        }
        audio_record_end();
        audio_power_end();
        free(buf);
    }

    if (s_rec_file) {
        storage_lock();
        wav_finalize(s_rec_file, s_rec_bytes);
        fclose(s_rec_file);
        storage_unlock();
        s_rec_file = nullptr;
    }
    s_rec_seq++;

    app_snapshot_t *s = app_state_begin();
    s->state = APP_IDLE;
    app_state_commit();

    if (s_rec_error) {
        app_state_set_status("SD error");
    } else if (s_rec_lowbat) {
        app_state_set_status("Battery low");
    } else {
        app_state_set_status("Ready");
    }
    vTaskDelete(nullptr);
}

static void stop_recording(void)
{
    s_rec_stop = true;
}

/* --------------------------- playback --------------------------- */

static esp_err_t load_req(const char *path, bool chime, play_req_t *r)
{
    uint32_t bytes = 0, rate = 0, off = 0;
    uint16_t ch = 0, bits = 0;
    storage_lock();
    esp_err_t ret = wav_read_info(path, &bytes, &rate, &ch, &bits, &off);
    storage_unlock();
    if (ret != ESP_OK) {
        return ret;
    }
    strlcpy(r->path, path, sizeof(r->path));
    r->bytes = bytes;
    r->rate = rate;
    r->ch = ch;
    r->offset = off;
    r->chime = chime;
    return ESP_OK;
}

static void start_playback(const char *path)
{
    if (app_state_state() != APP_IDLE) {
        return;
    }
    play_req_t r = {};
    if (load_req(path, false, &r) != ESP_OK) {
        app_state_set_status("Unsupported");
        return;
    }
    s_play = r;
    s_play_stop = false;

    app_snapshot_t *s = app_state_begin();
    s->state = APP_PLAYING;
    strlcpy(s->rec_name, base_name(path), sizeof(s->rec_name));
    app_state_commit();

    xTaskCreatePinnedToCore(player_task, "player", 6 * 1024, nullptr, 5, nullptr, 1);
}

static void play_one(uint8_t *buf)
{
    storage_lock();
    s_play_file = fopen(s_play.path, "rb");
    storage_unlock();
    if (!s_play_file) {
        return;
    }
    if (audio_power_begin() == ESP_OK) {
        if (audio_play_begin(s_play.rate, s_play.ch, settings()->volume) == ESP_OK) {
            storage_lock();
            fseek(s_play_file, (long)s_play.offset, SEEK_SET);
            storage_unlock();
            uint32_t remaining = s_play.bytes;
            while (!s_play_stop && remaining > 0) {
                size_t want = remaining > PLAY_CHUNK ? PLAY_CHUNK : remaining;
                storage_lock();
                size_t rd = fread(buf, 1, want, s_play_file);
                storage_unlock();
                if (rd == 0) {
                    break;
                }
                if (audio_play_write(buf, rd) != ESP_OK) {
                    break;
                }
                remaining -= rd;
            }
            audio_play_end();
        }
        audio_power_end();
    }
    storage_lock();
    fclose(s_play_file);
    storage_unlock();
    s_play_file = nullptr;
}

static void player_task(void *arg)
{
    uint8_t *buf = (uint8_t *)heap_caps_malloc(PLAY_CHUNK, MALLOC_CAP_SPIRAM);
    for (;;) {
        if (buf) {
            play_one(buf);
        }
        /* A chime queued while a user file played runs next; deciding under
         * the app_state lock keeps play_chime() from racing the IDLE switch. */
        app_snapshot_t *s = app_state_begin();
        bool again = s_chime_pending && buf;
        s_chime_pending = false;
        if (again) {
            s_play = s_chime_next;
            s_play_stop = false;
        } else {
            s->state = APP_IDLE;
        }
        app_state_commit();
        if (!again) {
            break;
        }
    }
    free(buf);
    app_state_set_status("Ready");
    vTaskDelete(nullptr);
}

static void stop_playback(void)
{
    s_play_stop = true;
}

/* --------------------------- agent chime ------------------------- */

/* Interlock (plan 3.4): never touch a recording; replace a user file; skip if
 * the chime is already playing. Rate-limited, chime and LED alike. */
static void play_chime(void)
{
    int64_t now = esp_timer_get_time() / 1000;
    if (now - s_last_alert_ms < AGENT_CHIME_MIN_INTERVAL_MS) {
        return;
    }
    s_last_alert_ms = now;

    if (app_state_state() == APP_RECORDING) {
        led_blink3();
        return;
    }
    if (!settings()->agent_sound) {
        return;
    }
    play_req_t r = {};
    esp_err_t err = storage_mounted() ? load_req(AGENT_SD_WAV_PATH, true, &r) : ESP_ERR_INVALID_STATE;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "chime %s unavailable: %s", AGENT_SD_WAV_PATH, esp_err_to_name(err));
        led_blink3();
        return;
    }

    bool start = false;
    app_snapshot_t *s = app_state_begin();
    if (s->state == APP_IDLE) {
        s_play = r;
        s_play_stop = false;
        s->state = APP_PLAYING;
        start = true;
    } else if (s->state == APP_PLAYING && !s_play.chime) {
        s_chime_next = r;
        s_chime_pending = true;
        s_play_stop = true;
    } else if (s->state == APP_RECORDING) {
        led_blink3();
    }
    app_state_commit();

    if (start) {
        xTaskCreatePinnedToCore(player_task, "player", 6 * 1024, nullptr, 5, nullptr, 1);
    }
}

/* ---------------------------- app task --------------------------- */

static void app_task(void *arg)
{
    app_event_t e;
    for (;;) {
        if (!app_state_wait(&e, portMAX_DELAY)) {
            continue;
        }
        switch (e.type) {
        case EVT_REC_START: start_recording(); break;
        case EVT_REC_STOP: stop_recording(); break;
        case EVT_PLAY_START: start_playback(e.path); break;
        case EVT_PLAY_STOP: stop_playback(); break;
        case EVT_AGENT_NOTIFY:
            if (e.arg != AGENT_IDLE) {
                play_chime();
            }
            break;
        case EVT_AGENT_DISMISS: usb_link_send_dismissed(e.path); break;
        default: break;
        }
    }
}

/* --------------------------- sensor task -------------------------- */

static void sensor_task(void *arg)
{
    int last_min = -1;
    int tick = 0;
    uint8_t batt_stable = battery_level();
    for (;;) {
        rtc_datetime_t t = {};
        rtc_get(&t);
        bool minute_changed = (t.min != last_min) || (tick == 0);

        float temp = 0, hum = 0;
        bool sen_ok = false;
        if (minute_changed) {
            sen_ok = sensor_read(&temp, &hum);
        }
        uint8_t batt = battery_level();
        if (batt > batt_stable && batt - batt_stable > BATT_HYSTERESIS) {
            batt_stable = batt;
        } else if (batt < batt_stable && batt_stable - batt > BATT_HYSTERESIS) {
            batt_stable = batt;
        }
        bool sd_ok = storage_mounted();

        app_snapshot_t cur;
        app_state_read(&cur);
        bool changed = minute_changed
            || cur.battery != batt_stable
            || cur.sd_ok != sd_ok
            || (minute_changed && (cur.sensor_ok != sen_ok || cur.temp_c != temp || cur.humidity != hum));

        if (changed) {
            app_snapshot_t *s = app_state_begin();
            if (minute_changed) {
                if (rtc_ok() && t.year > 2024) {
                    s->home_valid = true;
                    s->year = t.year;
                    s->month = t.month;
                    s->day = t.day;
                    s->hour = t.hour;
                    s->minute = t.min;
                    s->rtc_ok = true;
                } else {
                    s->home_valid = false;
                    s->rtc_ok = false;
                }
                s->sensor_ok = sen_ok;
                if (sen_ok) {
                    s->temp_c = temp;
                    s->humidity = hum;
                }
            }
            s->battery = batt_stable;
            s->sd_ok = sd_ok;
            app_state_commit();
        }

        last_min = t.min;
        tick++;
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}

/* ---------------------------- power task -------------------------- */

static void enter_sleep(void)
{
    ESP_LOGI(TAG, "Entering deep sleep");
    app_state_set_state(APP_SLEEPING);
    audio_deinit();
    board_div.POWEER_Audio_OFF();
    driver->EPD_Shutdown();
    board_div.POWEER_EPD_OFF();

    esp_sleep_enable_timer_wakeup(60ULL * 1000000ULL);
    uint64_t mask = (1ULL << BOOT_BUTTON_PIN) | (1ULL << PWR_BUTTON_PIN);
    rtc_gpio_pullup_en(BOOT_BUTTON_PIN);
    rtc_gpio_pulldown_dis(BOOT_BUTTON_PIN);
    rtc_gpio_pullup_en(PWR_BUTTON_PIN);
    rtc_gpio_pulldown_dis(PWR_BUTTON_PIN);
    esp_sleep_enable_ext1_wakeup(mask, ESP_EXT1_WAKEUP_ANY_LOW);

    /* Keep the battery latch (GPIO17) asserted through deep sleep. */
    rtc_gpio_hold_en((gpio_num_t)VBAT_PWR_PIN);

    esp_deep_sleep_start();
}

static void power_task(void *arg)
{
    uint64_t last_activity = app_state_last_activity_ms();
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        app_settings_t *cfg = settings();
        /* Deep sleep would drop USB and the notifier port with it. */
        if (cfg->auto_sleep_s == 0 || app_state_state() != APP_IDLE || usb_link_connected()) {
            last_activity = app_state_last_activity_ms();
            continue;
        }
        uint64_t now = (uint64_t)(esp_timer_get_time() / 1000);
        if (now - last_activity >= (uint64_t)cfg->auto_sleep_s * 1000ULL) {
            enter_sleep();
            last_activity = now;
        }
    }
}

/* --------------------------- power button ------------------------- */

static bool pwr_pressed(void)
{
    return gpio_get_level(PWR_BUTTON_PIN) == 0;
}

static bool wait_state(app_state_t want, uint32_t timeout_ms)
{
    for (uint32_t t = 0; t < timeout_ms; t += 50) {
        if (app_state_state() == want) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return app_state_state() == want;
}

static void power_off(void)
{
    ESP_LOGI(TAG, "Power off requested");
    app_state_t st = app_state_state();
    if (st == APP_RECORDING) {
        stop_recording();
    } else if (st == APP_PLAYING) {
        stop_playback();
    }
    if (st == APP_RECORDING || st == APP_PLAYING) {
        if (!wait_state(APP_IDLE, 5000)) {
            ESP_LOGW(TAG, "audio did not stop in time");
        }
    }

    app_state_set_state(APP_POWER_OFF);
    for (uint32_t t = 0; t < 5000 && !ui_pages_off_drawn(); t += 50) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    driver->EPD_Shutdown();
    board_div.POWEER_EPD_OFF();
    board_div.POWEER_Audio_OFF();

    /* The PWR button itself feeds the rail while held: power only drops on release. */
    while (pwr_pressed()) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    vTaskDelay(pdMS_TO_TICKS(50));
    board_div.VBAT_POWER_OFF();
    vTaskDelay(pdMS_TO_TICKS(1000));

    /* Still running: USB is powering the board. Sleep until a button press. */
    ESP_LOGI(TAG, "External power present, deep sleep instead");
    uint64_t mask = (1ULL << BOOT_BUTTON_PIN) | (1ULL << PWR_BUTTON_PIN);
    rtc_gpio_pullup_en(BOOT_BUTTON_PIN);
    rtc_gpio_pulldown_dis(BOOT_BUTTON_PIN);
    rtc_gpio_pullup_en(PWR_BUTTON_PIN);
    rtc_gpio_pulldown_dis(PWR_BUTTON_PIN);
    esp_sleep_enable_ext1_wakeup(mask, ESP_EXT1_WAKEUP_ANY_LOW);
    esp_deep_sleep_start();
}

static void button_task(void *arg)
{
    /* Arm only after a release: the press that powered on or woke the board
     * must not count as a power-off hold. */
    bool armed = false;
    uint32_t held_ms = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(50));
        if (!pwr_pressed()) {
            armed = true;
            held_ms = 0;
            continue;
        }
        if (!armed) {
            continue;
        }
        app_state_note_activity();
        held_ms += 50;
        if (held_ms >= PWR_HOLD_OFF_MS) {
            power_off();
        }
    }
}

/* ----------------------------- start ----------------------------- */

void user_app_start(void)
{
    xTaskCreatePinnedToCore(app_task, "app", 5 * 1024, nullptr, 5, nullptr, 1);
    xTaskCreatePinnedToCore(sensor_task, "sensor", 4 * 1024, nullptr, 3, nullptr, 0);
    xTaskCreatePinnedToCore(power_task, "power", 3 * 1024, nullptr, 2, nullptr, 0);
    xTaskCreatePinnedToCore(button_task, "button", 3 * 1024, nullptr, 3, nullptr, 0);
}
