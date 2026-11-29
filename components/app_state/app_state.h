#ifndef APP_STATE_H
#define APP_STATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "storage_bsp.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    APP_IDLE = 0,
    APP_RECORDING,
    APP_PLAYING,
    APP_SLEEPING,
    APP_POWER_OFF,
} app_state_t;

typedef enum {
    EVT_REC_START = 0,
    EVT_REC_STOP,
    EVT_PLAY_START,
    EVT_PLAY_STOP,
    EVT_AGENT_NOTIFY,   /* arg = agent_kind_t */
    EVT_AGENT_CLEAR,
    EVT_AGENT_DISMISS,  /* path = notice id */
} app_event_type_t;

typedef struct {
    app_event_type_t type;
    int32_t arg;
    char path[320];
} app_event_t;

typedef enum {
    AGENT_PERMISSION = 0,
    AGENT_QUESTION,
    AGENT_IDLE,
} agent_kind_t;

#define AGENT_ID_LEN 17
#define AGENT_NAME_LEN 17
#define AGENT_TITLE_LEN 25
#define AGENT_MSG_LEN 161
#define AGENT_PROJ_LEN 25

typedef struct {
    bool active;
    agent_kind_t kind;
    char id[AGENT_ID_LEN];
    char agent[AGENT_NAME_LEN];
    char title[AGENT_TITLE_LEN];
    char msg[AGENT_MSG_LEN];
    char proj[AGENT_PROJ_LEN];
    uint8_t pending;     /* notices received while this one was showing */
    int8_t hour, minute; /* receive time, -1 if unknown */
} agent_notice_t;

typedef struct {
    agent_notice_t notice;   /* permission / question: overlay */
    bool idle_badge;         /* idle: badge on Home only */
    char idle_id[AGENT_ID_LEN];
    char idle_agent[AGENT_NAME_LEN];
} agent_state_t;

typedef struct {
    app_state_t state;
    bool rtc_ok;
    bool sd_ok;
    bool sensor_ok;
    bool in_player;               /* Files -> player sub-view */
    char status[32];              /* Record page status line */
    char rec_name[STORAGE_NAME_LEN];
    uint32_t rec_seconds;
    /* Home */
    bool home_valid;
    int hour;
    int minute;
    int day;
    int month;
    int year;
    float temp_c;
    float humidity;
    uint8_t battery;
    agent_state_t agent;
} app_snapshot_t;

void app_state_init(void);

app_state_t app_state_state(void);
void app_state_set_state(app_state_t s);

/* Writers: begin() locks, commit() bumps version and unlocks. */
app_snapshot_t *app_state_begin(void);
void app_state_commit(void);

/* Readers: copy out without bumping the version. */
void app_state_read(app_snapshot_t *out);
uint32_t app_state_version(void);

void app_state_set_status(const char *fmt, ...);

/* User-activity timestamp in ms (from esp_timer_get_time) for idle detection. */
void app_state_note_activity(void);
uint64_t app_state_last_activity_ms(void);

bool app_state_post(app_event_type_t type, const char *path);
bool app_state_post_arg(app_event_type_t type, int32_t arg, const char *path);

/* Agent notices. n->kind selects overlay (permission/question) or idle badge;
 * active/pending/hour/minute are filled in here. */
void app_state_agent_notify(const agent_notice_t *n);
/* id NULL or "" clears everything; returns true if anything changed. */
bool app_state_agent_clear(const char *id);
/* User tapped Dismiss: hides the notice, copies its id out. False if none showing. */
bool app_state_agent_dismiss(char *id_out, size_t id_len);
bool app_state_wait(app_event_t *e, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif

#endif
