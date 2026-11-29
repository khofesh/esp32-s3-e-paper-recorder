#include "usb_link.h"

#include "app_state.h"
#include "user_config.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "cJSON.h"

#include <stdio.h>
#include <string.h>

static const char *TAG = "usb_link";

static char s_line[USB_LINK_LINE_MAX + 1];
static size_t s_len;
static bool s_overflow;

/* Protocol replies go through stdout so the newlib lock keeps them from
 * interleaving with ESP_LOGx lines. The USJ VFS (driver mode) drops output
 * after a short timeout when the host is not reading. */
static void send_json(cJSON *o)
{
    char *txt = cJSON_PrintUnformatted(o);
    if (!txt) {
        return;
    }
    flockfile(stdout);
    fputs("@AN ", stdout);
    fputs(txt, stdout);
    fputc('\n', stdout);
    fflush(stdout);
    funlockfile(stdout);
    cJSON_free(txt);
}

static void send_simple(const char *t, const char *key, const char *val)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) {
        return;
    }
    cJSON_AddStringToObject(o, "t", t);
    if (key && val) {
        cJSON_AddStringToObject(o, key, val);
    }
    send_json(o);
    cJSON_Delete(o);
}

/* Copy with truncation; any non-ASCII UTF-8 sequence becomes one '?',
 * control characters become spaces. */
static void copy_field(char *dst, size_t n, const cJSON *item)
{
    dst[0] = '\0';
    if (!cJSON_IsString(item) || !item->valuestring) {
        return;
    }
    const uint8_t *s = (const uint8_t *)item->valuestring;
    size_t o = 0;
    while (*s && o + 1 < n) {
        uint8_t c = *s;
        if (c < 0x80) {
            dst[o++] = (c < 0x20 || c == 0x7f) ? ' ' : (char)c;
            s++;
        } else {
            dst[o++] = '?';
            s++;
            while ((*s & 0xC0) == 0x80) {
                s++;
            }
        }
    }
    dst[o] = '\0';
}

static const char *state_name(app_state_t st)
{
    switch (st) {
    case APP_RECORDING: return "recording";
    case APP_PLAYING: return "playing";
    case APP_SLEEPING: return "sleeping";
    case APP_POWER_OFF: return "off";
    default: return "idle";
    }
}

static agent_kind_t parse_kind(const cJSON *k)
{
    if (cJSON_IsString(k) && k->valuestring) {
        if (strcmp(k->valuestring, "question") == 0) return AGENT_QUESTION;
        if (strcmp(k->valuestring, "idle") == 0) return AGENT_IDLE;
    }
    return AGENT_PERMISSION;
}

static void handle_line(const char *line)
{
    cJSON *root = cJSON_Parse(line);
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        send_simple("err", "why", "parse");
        return;
    }
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(root, "t");
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "id");
    const char *ts = cJSON_IsString(t) ? t->valuestring : "";

    if (strcmp(ts, "ping") == 0) {
        cJSON *o = cJSON_CreateObject();
        if (o) {
            cJSON_AddStringToObject(o, "t", "pong");
            cJSON_AddStringToObject(o, "fw", esp_app_get_description()->version);
            cJSON_AddStringToObject(o, "busy", state_name(app_state_state()));
            send_json(o);
            cJSON_Delete(o);
        }
    } else if (strcmp(ts, "notify") == 0) {
        agent_notice_t n = {};
        copy_field(n.id, sizeof(n.id), id);
        if (n.id[0] == '\0') {
            send_simple("err", "why", "id");
        } else {
            n.kind = parse_kind(cJSON_GetObjectItemCaseSensitive(root, "kind"));
            copy_field(n.agent, sizeof(n.agent), cJSON_GetObjectItemCaseSensitive(root, "agent"));
            copy_field(n.title, sizeof(n.title), cJSON_GetObjectItemCaseSensitive(root, "title"));
            copy_field(n.msg, sizeof(n.msg), cJSON_GetObjectItemCaseSensitive(root, "msg"));
            copy_field(n.proj, sizeof(n.proj), cJSON_GetObjectItemCaseSensitive(root, "proj"));
            app_state_agent_notify(&n);
            app_state_post_arg(EVT_AGENT_NOTIFY, n.kind, n.id);
            ESP_LOGI(TAG, "notify id=%s kind=%d agent=%s title=%s", n.id, (int)n.kind, n.agent, n.title);
            send_simple("ack", "id", n.id);
        }
    } else if (strcmp(ts, "clear") == 0) {
        char cid[AGENT_ID_LEN];
        copy_field(cid, sizeof(cid), id);
        if (app_state_agent_clear(cid)) {
            app_state_post(EVT_AGENT_CLEAR, cid);
        }
        ESP_LOGI(TAG, "clear id=%s", cid[0] ? cid : "*");
        send_simple("ack", cid[0] ? "id" : nullptr, cid[0] ? cid : nullptr);
    } else {
        send_simple("err", "why", "type");
    }
    cJSON_Delete(root);
}

static void feed(const uint8_t *buf, int n)
{
    for (int i = 0; i < n; i++) {
        char c = (char)buf[i];
        if (c == '\n' || c == '\r') {
            if (s_overflow) {
                send_simple("err", "why", "long");
            } else if (s_len > 0 && s_line[0] == '{') {
                s_line[s_len] = '\0';
                handle_line(s_line);
            }
            s_len = 0;
            s_overflow = false;
        } else if (s_overflow) {
            continue;
        } else if (s_len < USB_LINK_LINE_MAX) {
            s_line[s_len++] = c;
        } else {
            s_overflow = true;
        }
    }
}

static void usb_link_task(void *arg)
{
    uint8_t buf[64];
    for (;;) {
        int n = usb_serial_jtag_read_bytes(buf, sizeof(buf), pdMS_TO_TICKS(1000));
        if (n > 0) {
            feed(buf, n);
        }
    }
}

esp_err_t usb_link_init(void)
{
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    cfg.rx_buffer_size = 1024;
    cfg.tx_buffer_size = 1024;
    esp_err_t err = usb_serial_jtag_driver_install(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "driver install: %s", esp_err_to_name(err));
        return err;
    }
    usb_serial_jtag_vfs_use_driver();
    if (xTaskCreatePinnedToCore(usb_link_task, "usb_link", 4 * 1024, nullptr, 3, nullptr, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool usb_link_connected(void)
{
    return usb_serial_jtag_is_connected();
}

void usb_link_send_dismissed(const char *id)
{
    send_simple("dismissed", "id", id);
}
