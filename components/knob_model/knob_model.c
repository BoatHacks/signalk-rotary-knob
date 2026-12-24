/* SPDX-License-Identifier: Apache-2.0 */
#include "knob_model.h"

#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "espos_event.h"
#include "espos_ota.h"
#include "espos_sk.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"
#include "freertos/portmacro.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "knob_actions.h"
#include "knob_config.h"
#include "knob_hid.h"
#include "espos_wifi.h"
#include "esp_app_desc.h"
#include "esp_system.h"
#include "knob_logic.h"
#include "knob_demo.h"
#include "knob_autodemo.h"
#include "input.h"
#include "knob_motor.h"
#include "knob_gauge.h"
#include "knob_ha.h"
#include "knob_home.h"
#include "knob_net.h"
#include "knob_power.h"
#include "lv_port.h"
#include "lvgl.h"
#include "usb_dev.h"

static const char *TAG = "knob_model";

/* ------------------------------------------------------------------------------------------------------------------
 * Configuration. Compiled in for now, the knob_config component (NVS and the espOS settings page) replaces it.
 * ---------------------------------------------------------------------------------------------------------------- */

/* Loaded from the espOS settings store (knob_config) at start: the autopilot id, the heading source, the default anchor radius
 * and the light channels (name, path, relay or dimmer). Changes on the settings page apply after a restart. */
static knob_cfg_t s_cfg;
#define s_lights s_cfg.lights
#define N_LIGHTS s_cfg.n_lights

/* Stale timeouts, ms. 0 = never stale by age (event driven values). The server publishes no meta.timeout for these paths. */
#define T_HEADING 5000
#define T_AP      8000   /* the autopilot is polled every 2 s */
#define T_ANCHOR  10000

#define T_GPS_LOST   30000  /* armed anchor and no position update for this long: GPS lost alarm */
#define T_BOOT_HID 10000    /* boot window in which a USB host brings back the USB-HID mode */
#define T_BOOT_GRACE 45000  /* no GPS lost alarm in the first seconds after boot */

/* ------------------------------------------------------------------------------------------------------------------
 * State, written by the stream callback and the worker, read by the model task. One short critical section each.
 * ---------------------------------------------------------------------------------------------------------------- */

typedef struct {
    bool night_known, night;
    double heading_true, heading_mag;           /* rad */
    uint32_t heading_true_ms, heading_mag_ms;   /* knob time of arrival, 0 = never */
    bool gps_known, gps_fix;
    bool pos_valid;
    double lat, lon;
    uint32_t pos_ms;
    int8_t light[8];                            /* -1 unknown, 0 off, 1 on */
    uint8_t light_pct[8];                       /* 0..100, a dimmer's ratio (a relay has 0 or 100) */
    uint32_t light_ms;
    bool anchor_seen, anchor_on;
    float anchor_curr_m, anchor_max_m, anchor_dist_bow_m, anchor_bearing_rad;
    uint32_t anchor_ms;
    char alarm_state[12];                       /* notifications.navigation.anchor state, "" none */
    bool ap_known, ap_engaged, ap_has_target;
    double ap_target_rad;
    uint8_t ap_state;                            /* knob_ap_state_t from the poll */
    double wind_awa_rad, wind_tgt_rad;
    uint32_t wind_ms, wind_tgt_ms;
    double xte_m, crs_brg_rad, crs_dist_m;
    uint32_t crs_ms;
    bool crs_next;                               /* a next point is set */
    uint32_t ap_ms;
    uint32_t last_rx_ms;
    /* Stale timeouts in ms. Defaults from the T_* constants, replaced by the key's meta.timeout (seconds) when the server
     * publishes one. 0 = never stale by age. */
    uint32_t to_heading_true, to_heading_mag, to_anchor;
    /* signalk-jukebox (#6) */
    int16_t vol_master;                          /* 0..100, -1 never */
    uint32_t vol_master_ms;
    uint8_t play_state;                          /* marine_play_state_t */
    char track[40], artist[32];
    struct {
        char id[24], name[16];
        int16_t vol;                             /* -1 never */
        uint32_t vol_ms;
        bool connected;
        bool muted;
    } zone[MARINE_MAX_VOL_ZONES];

    /* motor (#8), propulsion.<knob.motor_id> */
    uint8_t gear;                                /* knob_gear_t */
    uint32_t gear_ms;
    double rpm_hz;
    uint32_t rpm_ms;
    double torque;                               /* ratio */
    uint32_t torque_ms;
    double thr;                                  /* reported throttle, ratio -1..1 */
    uint32_t thr_ms;
    double power_w;
    uint32_t power_ms;
} model_t;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static model_t s_m;

/* Motor (#8). The paths are built at subscribe time from knob.motor_id (a change applies after a restart). The state machine
 * is knob_motor in knob_logic, under s_mux: clicks and presses come from the input task, the tick from the model task. */
static char s_mp_gear[64], s_mp_rpm[64], s_mp_torque[64], s_mp_thr[64], s_mp_power[128];
static knob_motor_t s_motor;
static TaskHandle_t s_model_task;

/* Gauges (#16): the value and meta of each configured path. Written by the stream task only (value and meta items), copied
 * out under s_mux by the model task. */
static knob_gauge_src_t s_gauge[KNOB_GAUGE_MAX];
static knob_gauge_src_t s_gauge_tmp;   /* the stream task's working copy */

/* Home Assistant (#19): the entities of the HOME pages. Written by the link's task (in demo mode by the model on an action),
 * read under s_mux. The link's settings are read once at boot. */
static bool s_demo;                                  /* (defined again below, where the demo lives) */
static knob_cfg_home_t s_hcfg;
static knob_home_ent_t s_home[KNOB_HOME_MAX];
static knob_home_ent_t s_home_tmp[KNOB_HOME_MAX];   /* the link task's working copy */
static char s_home_unit[12];                         /* Home Assistant's temperature unit */
static volatile uint16_t s_home_fail_seq;
static volatile uint8_t s_home_fail_page;
static int s_home_n;                                 /* pages: the configured entities, or the demo's */
static bool s_home_started;
static bool s_home_locked;                           /* the address changed under the token: nothing is sent */
static bool s_no_sk;                                 /* knob.signalk off: the SignalK client was stopped at boot */

/* A mode that needs SignalK is off while knob.signalk is off, except in demo mode (simulated, everything shows). */
static bool sk_allows(int mode)
{
    return s_cfg.signalk || s_cfg.demo || !knob_mode_needs_signalk(mode);
}

static void home_failed(int page)
{
    s_home_fail_page = (uint8_t)page;
    uint16_t n = (uint16_t)(s_home_fail_seq + 1);
    s_home_fail_seq = n ? n : 1;
}

/* The link's task is the only writer outside demo mode: reading s_home without the lock is safe there. */
static void ha_on_event(const char *json, size_t len)
{
    memcpy(s_home_tmp, s_home, sizeof(s_home));
    int n = knob_home_apply(s_home_tmp, s_home_n, json, len);
    if (n <= 0) return;
    portENTER_CRITICAL(&s_mux);
    memcpy(s_home, s_home_tmp, sizeof(s_home));
    portEXIT_CRITICAL(&s_mux);
}

static void ha_on_temp_unit(const char *u)
{
    portENTER_CRITICAL(&s_mux);
    snprintf(s_home_unit, sizeof(s_home_unit), "%s", u);
    portEXIT_CRITICAL(&s_mux);
}

static void ha_on_result(int page, bool ok)
{
    if (!ok) home_failed(page);
}

/* Starts the link once HOME is on and set up. Called at boot and when HOME is switched on. */
static void home_start(void)
{
    if (s_home_started || s_demo || !s_cfg.home_mode) return;
    if (s_home_locked) {
        ESP_LOGW(TAG, "HOME: the Home Assistant URL changed but the token did not. Enter a new token, or remove it, restart "
                      "and enter it again");
        return;
    }
    if (!s_hcfg.url[0] || !s_hcfg.token[0] || s_hcfg.n == 0) {
        ESP_LOGW(TAG, "HOME: Home Assistant not set up (URL, token and entities on the settings page)");
        return;
    }
    static const knob_ha_cb_t cb = { .on_event = ha_on_event, .on_temp_unit = ha_on_temp_unit, .on_result = ha_on_result };
    esp_err_t e = knob_ha_start(s_hcfg.url, s_hcfg.token, s_hcfg.ids, s_hcfg.n, &cb);
    s_home_started = e == ESP_OK;
    ESP_LOGI(TAG, "HOME: Home Assistant link %s, %d entit%s", e == ESP_OK ? "started" : esp_err_to_name(e), s_hcfg.n,
             s_hcfg.n == 1 ? "y" : "ies");
}

/* The HOME screen's set and press actions: to Home Assistant, or to the simulated entities in demo mode. */
static void home_action(const marine_ui_action_t *a)
{
    int page = (int)a->meta;
    if (page < 0 || page >= s_home_n) return;
    knob_home_ent_t e;
    portENTER_CRITICAL(&s_mux);
    e = s_home[page];
    portEXIT_CRITICAL(&s_mux);
    knob_home_call_t c;
    bool ok = a->action == MARINE_ACT_HOME_SET ? knob_home_call_set(&e, a->value / 100.0, &c) : knob_home_call_press(&e, &c);
    if (!ok) return;
    if (s_demo) {
        portENTER_CRITICAL(&s_mux);
        knob_home_demo_call(&s_home[page], &c);
        portEXIT_CRITICAL(&s_mux);
        return;
    }
    if (!knob_ha_call(page, &c, e.id)) home_failed(page);   /* not online, or the queue is full: nothing was sent */
}

/* A value or meta item for a gauge path: true when it was one. Stream task. */
static bool gauge_update(const espos_sk_update_t *u)
{
    bool any = false;
    for (int i = 0; i < s_cfg.n_gauges && i < KNOB_GAUGE_MAX; i++) {
        if (strcmp(u->path, s_cfg.gauges[i].path) != 0) continue;
        double d;
        s_gauge_tmp = s_gauge[i];   /* this task is the only writer: reading without the lock is safe */
        if (u->meta_json) knob_gauge_meta(&s_gauge_tmp, u->meta_json);
        else if (u->value_json && knob_parse_num(u->value_json, &d)) knob_gauge_value(&s_gauge_tmp, d, (uint32_t)(esp_timer_get_time() / 1000));
        else continue;
        portENTER_CRITICAL(&s_mux);
        s_gauge[i] = s_gauge_tmp;
        portEXIT_CRITICAL(&s_mux);
        if (u->meta_json) ESP_LOGI(TAG, "gauge %d %s: units '%s', %u zone(s)", i + 1, u->path, s_gauge_tmp.units, (unsigned)s_gauge_tmp.n_zones);
        any = true;
    }
    return any;
}

static volatile bool s_heading_frozen;
static volatile bool s_bypass_net;
static volatile uint8_t s_action_result;      /* what became of the last anchor action, marine_action_result_t */
static volatile uint16_t s_action_result_seq; /* 0 = none yet, changes with every result */
static volatile bool s_force_down;
static bool s_token_verified;           /* the token was verified since boot: the splash is done (model task only) */
static volatile uint16_t s_control_on_seq;  /* counts allow control going on from the web page or the API */
static volatile int s_last_alarm;            /* marine_alarm_type_t of the latest snapshot, for the status API */
static volatile bool s_boot_hid;        /* USB-HID was the last mode and the boot window is open */
static marine_ui_mode_t s_boot_mode;    /* the mode restored at boot */
static volatile int s_night_override;   /* 0 follow the server, 1 night, 2 day: the stored night_mode, serial n changes it
                                           for the session */
static volatile bool s_write_from_knob;  /* a setting is being stored from the settings screen (no CONTROL ON notice) */
static volatile uint32_t s_ap_until_ms;  /* the setup access point opened from the settings closes then, 0 = not open */
#define T_SETUP_AP 600000                /* 10 min */
static void setup_ap(bool open);

/* Demo mode (#4): chosen at boot from knob.demo. The simulation writes the model state that SignalK would, so the snapshot is
 * built the same way, and the UI's actions are applied to it instead of being sent. */
static bool s_demo;
static knob_demo_t s_dm;
/* Automatic demo (#10): the step player, run by the input task's hook. */
static knob_ad_t s_ad;
static volatile char s_ad_cmd;            /* 'p' toggle (serial), 'S' start, 'X' stop (setting changed): handled in the hook */
static volatile bool s_ad_shown_off;      /* the script stored DEMO MODE OFF: shown, not applied */
static volatile uint8_t s_ad_hid = HID_PROFILE_NAV_KEYS; /* the HID profile while the automatic demo runs, never stored */
static volatile uint32_t s_ad_boot_ms;    /* the simulated boot started, 0 = none */
static volatile bool s_cfg_loaded;        /* knob_model_subscribe() has read the settings */
static volatile bool s_ad_toggle_held;    /* a serial p before that: done once the settings are loaded */
static int32_t s_demo_pos_ms = -1;        /* demo playback position */
static bool ad_active(void) { return knob_ad_active(&s_ad); }

/* The idle timers for marine_ui: the stored ones, or none while the automatic demo is set (AUTO, QUIET) or running, so the
 * screen never dims or goes dark in a demo (owner, 2026-11-24). Call under the LVGL port lock. */
static void apply_power(void)
{
    bool demo_on = (s_cfg.demo && s_cfg.demo_auto) || knob_ad_active(&s_ad);
    marine_ui_set_power(demo_on ? 0 : s_cfg.dim_after_ms, s_cfg.dim_level_pct, demo_on ? 0 : s_cfg.off_after_ms);
}
static marine_ui_mode_t first_enabled_mode(void);   /* MODES page: below */
static void hook_action_result(uint8_t code);
static volatile int s_alarm_inject;     /* 0 none, else marine_alarm_type_t */
static volatile int s_acked;            /* marine_alarm_type_t the user acknowledged, 0 none */

static volatile int s_phase;
static volatile uint32_t s_loop_ms, s_apply_done_ms;

static uint32_t ms_now(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

/* ------------------------------------------------------------------------------------------------------------------
 * Stream callback: runs on the espOS stream task. Copy and return, never block.
 * ---------------------------------------------------------------------------------------------------------------- */

/* The value helpers live in knob_logic (pure C, unit tested on a host). */
#define parse_num knob_parse_num
#define parse_str knob_parse_str
#define obj_num knob_obj_num
#define obj_str knob_obj_str

/* entertainment.jukebox.*: master volume, playback state and track, and the zones (found at run time, up to 4). */
static void jukebox_update(const char *p, const char *v, uint32_t now)
{
    double d;
    char s[16], id[24], key[16];
    if (!strcmp(p, "entertainment.jukebox.playback.volume")) {
        if (parse_num(v, &d)) {
            portENTER_CRITICAL(&s_mux);
            s_m.vol_master = (int16_t)knob_vol_pct(d);
            s_m.vol_master_ms = now;
            portEXIT_CRITICAL(&s_mux);
        }
    } else if (!strcmp(p, "entertainment.jukebox.playback.state")) {
        if (parse_str(v, s, sizeof(s))) {
            portENTER_CRITICAL(&s_mux);
            s_m.play_state = !strcmp(s, "playing") ? MARINE_PLAY_PLAYING : !strcmp(s, "paused") ? MARINE_PLAY_PAUSED : MARINE_PLAY_STOPPED;
            portEXIT_CRITICAL(&s_mux);
        }
    } else if (!strcmp(p, "entertainment.jukebox.playback.track")) {
        char name[40] = "", artist[32] = "";
        if (strcmp(v, "null") != 0) {
            obj_str(v, "name", name, sizeof(name));
            obj_str(v, "artist", artist, sizeof(artist));
        }
        portENTER_CRITICAL(&s_mux);
        memcpy(s_m.track, name, sizeof(s_m.track));
        memcpy(s_m.artist, artist, sizeof(s_m.artist));
        portEXIT_CRITICAL(&s_mux);
    } else if (knob_jukebox_zone_path(p, id, sizeof(id), key, sizeof(key))) {
        portENTER_CRITICAL(&s_mux);
        int z = -1;
        for (int i = 0; i < MARINE_MAX_VOL_ZONES && z < 0; i++) if (!strcmp(s_m.zone[i].id, id)) z = i;
        for (int i = 0; i < MARINE_MAX_VOL_ZONES && z < 0; i++) {
            if (!s_m.zone[i].id[0]) {
                z = i;
                memcpy(s_m.zone[i].id, id, sizeof(s_m.zone[i].id));
                s_m.zone[i].vol = -1;
                s_m.zone[i].connected = true;
            }
        }
        if (z >= 0) {
            if (!strcmp(key, "volume") && parse_num(v, &d)) {
                s_m.zone[z].vol = (int16_t)knob_vol_pct(d);
                s_m.zone[z].vol_ms = now;
            } else if (!strcmp(key, "connected")) {
                s_m.zone[z].connected = strncmp(v, "false", 5) != 0;
            } else if (!strcmp(key, "muted")) {
                s_m.zone[z].muted = strncmp(v, "true", 4) == 0;
            }
        }
        portEXIT_CRITICAL(&s_mux);
    }
}

static void on_update(const espos_sk_update_t *u, void *arg)
{
    (void)arg;
    if (!u->path) return;
    if (gauge_update(u) && u->meta_json) return;
    if (u->meta_json) { /* a meta item: only the timeout is used */
        double t;
        if (obj_num(u->meta_json, "timeout", &t) && t >= 0) {
            uint32_t ms_to = (uint32_t)(t * 1000.0);
            portENTER_CRITICAL(&s_mux);
            if (!strcmp(u->path, "navigation.headingTrue")) s_m.to_heading_true = ms_to;
            else if (!strcmp(u->path, "navigation.headingMagnetic")) s_m.to_heading_mag = ms_to;
            else if (!strncmp(u->path, "navigation.anchor.", 18)) s_m.to_anchor = ms_to;
            portEXIT_CRITICAL(&s_mux);
        }
        return;
    }
    if (!u->value_json) return;
    const char *p = u->path, *v = u->value_json;
    uint32_t now = ms_now();
    double d;
    char s[16];

    portENTER_CRITICAL(&s_mux);
    s_m.last_rx_ms = now;
    portEXIT_CRITICAL(&s_mux);

    if (!strcmp(p, "environment.mode")) {
        if (parse_str(v, s, sizeof(s))) {
            portENTER_CRITICAL(&s_mux);
            s_m.night_known = true;
            s_m.night = !strcmp(s, "night");
            portEXIT_CRITICAL(&s_mux);
        }
    } else if (!strcmp(p, "navigation.headingTrue")) {
        if (!s_heading_frozen && parse_num(v, &d)) {
            portENTER_CRITICAL(&s_mux);
            s_m.heading_true = d; s_m.heading_true_ms = now;
            portEXIT_CRITICAL(&s_mux);
        }
    } else if (!strcmp(p, "navigation.headingMagnetic")) {
        if (!s_heading_frozen && parse_num(v, &d)) {
            portENTER_CRITICAL(&s_mux);
            s_m.heading_mag = d; s_m.heading_mag_ms = now;
            portEXIT_CRITICAL(&s_mux);
        }
    } else if (!strcmp(p, "navigation.gnss.methodQuality")) {
        char q[24];
        if (parse_str(v, q, sizeof(q))) {
            portENTER_CRITICAL(&s_mux);
            s_m.gps_known = true;
            s_m.gps_fix = strstr(q, "no GPS") == NULL;
            portEXIT_CRITICAL(&s_mux);
        }
    } else if (!strcmp(p, "navigation.position")) {
        double la, lo;
        if (obj_num(v, "latitude", &la) && obj_num(v, "longitude", &lo)) {
            portENTER_CRITICAL(&s_mux);
            s_m.pos_valid = true; s_m.lat = la; s_m.lon = lo; s_m.pos_ms = now;
            portEXIT_CRITICAL(&s_mux);
        }
    } else if (!strncmp(p, "navigation.anchor.", 18)) {
        const char *k = p + 18;
        portENTER_CRITICAL(&s_mux);
        s_m.anchor_seen = true;
        s_m.anchor_ms = now;
        if (!strcmp(k, "state") && parse_str(v, s, sizeof(s))) {
            s_m.anchor_on = !strcmp(s, "on");
        } else if (!strcmp(k, "currentRadius")) {
            s_m.anchor_curr_m = parse_num(v, &d) ? (float)d : 0;
        } else if (!strcmp(k, "maxRadius")) {
            s_m.anchor_max_m = parse_num(v, &d) ? (float)d : 0;
        } else if (!strcmp(k, "distanceFromBow")) {
            s_m.anchor_dist_bow_m = parse_num(v, &d) ? (float)d : 0;
        } else if (!strcmp(k, "bearingTrue")) {
            s_m.anchor_bearing_rad = parse_num(v, &d) ? (float)d : 0;
        }
        portEXIT_CRITICAL(&s_mux);
    } else if (!strcmp(p, "environment.wind.angleApparent")) {
        if (parse_num(v, &d)) {
            portENTER_CRITICAL(&s_mux);
            s_m.wind_awa_rad = d; s_m.wind_ms = now;
            portEXIT_CRITICAL(&s_mux);
        }
    } else if (!strcmp(p, "steering.autopilot.target.windAngleApparent")) {
        bool ok = parse_num(v, &d);
        portENTER_CRITICAL(&s_mux);
        s_m.wind_tgt_rad = ok ? d : 0; s_m.wind_tgt_ms = ok ? now : 0;
        portEXIT_CRITICAL(&s_mux);
    } else if (!strncmp(p, "navigation.course.", 18)) {
        const char *k = p + 18;
        bool ok = parse_num(v, &d);
        portENTER_CRITICAL(&s_mux);
        if (!strcmp(k, "calcValues.crossTrackError") && ok) { s_m.xte_m = d; s_m.crs_ms = now; }
        else if (!strcmp(k, "calcValues.bearingTrue") && ok) s_m.crs_brg_rad = d;
        else if (!strcmp(k, "calcValues.distance") && ok) s_m.crs_dist_m = d;
        else if (!strcmp(k, "nextPoint")) s_m.crs_next = strcmp(v, "null") != 0;
        portEXIT_CRITICAL(&s_mux);
    } else if (!strncmp(p, "entertainment.jukebox.", 22)) {
        jukebox_update(p, v, now);
    } else if (!strcmp(p, "notifications.navigation.anchor")) {
        char st[12] = "";
        if (strcmp(v, "null") && obj_str(v, "state", st, sizeof(st))) {
            /* keep it */
        }
        portENTER_CRITICAL(&s_mux);
        strncpy(s_m.alarm_state, st, sizeof(s_m.alarm_state) - 1);
        s_m.alarm_state[sizeof(s_m.alarm_state) - 1] = '\0';
        portEXIT_CRITICAL(&s_mux);
    } else if (s_mp_gear[0] && !strcmp(p, s_mp_gear)) {
        knob_gear_t g = knob_gear_from_str(v);
        portENTER_CRITICAL(&s_mux);
        s_m.gear = (uint8_t)g;
        s_m.gear_ms = g != KNOB_GEAR_UNKNOWN ? now : 0; /* an unknown word counts as no gear at all */
        portEXIT_CRITICAL(&s_mux);
    } else if (s_mp_rpm[0] && !strcmp(p, s_mp_rpm)) {
        if (parse_num(v, &d)) { portENTER_CRITICAL(&s_mux); s_m.rpm_hz = d; s_m.rpm_ms = now; portEXIT_CRITICAL(&s_mux); }
    } else if (s_mp_torque[0] && !strcmp(p, s_mp_torque)) {
        if (parse_num(v, &d)) { portENTER_CRITICAL(&s_mux); s_m.torque = d; s_m.torque_ms = now; portEXIT_CRITICAL(&s_mux); }
    } else if (s_mp_thr[0] && !strcmp(p, s_mp_thr)) {
        if (parse_num(v, &d)) { portENTER_CRITICAL(&s_mux); s_m.thr = d; s_m.thr_ms = now; portEXIT_CRITICAL(&s_mux); }
    } else if (s_mp_power[0] && !strcmp(p, s_mp_power)) {
        if (parse_num(v, &d)) { portENTER_CRITICAL(&s_mux); s_m.power_w = d; s_m.power_ms = now; portEXIT_CRITICAL(&s_mux); }
    } else {
        for (int i = 0; i < N_LIGHTS; i++) {
            if (!strcmp(p, s_lights[i].path)) {
                int8_t val = -1;
                uint8_t pct = 0;
                if (parse_num(v, &d)) {
                    if (s_lights[i].onoff) pct = d > 0.5 ? 100 : 0;
                    else if (d > 0) pct = d >= 1.0 ? 100 : (uint8_t)lround(d * 100.0);
                    if (!s_lights[i].onoff && d > 0 && pct == 0) pct = 1; /* barely on is not off */
                    val = pct > 0;
                } else if (!strcmp(v, "true")) {
                    val = 1;
                    pct = 100;
                } else if (!strcmp(v, "false")) {
                    val = 0;
                }
                portENTER_CRITICAL(&s_mux);
                s_m.light[i] = val;
                s_m.light_pct[i] = pct;
                s_m.light_ms = now;
                portEXIT_CRITICAL(&s_mux);
                break;
            }
        }
    }
}

static void subscribe_all(void)
{
    static const struct { const char *pat; uint32_t period; } subs[] = {
        { "environment.mode", 0 },
        { "navigation.headingTrue", 500 },
        { "navigation.headingMagnetic", 500 },
        { "navigation.gnss.methodQuality", 2000 },
        { "navigation.position", 2000 },
        { "navigation.anchor.*", 1000 },
        { "notifications.navigation.anchor", 0 },
        { "environment.wind.angleApparent", 500 },
        { "steering.autopilot.target.windAngleApparent", 0 },
        { "navigation.course.calcValues.crossTrackError", 1000 },
        { "navigation.course.calcValues.bearingTrue", 1000 },
        { "navigation.course.calcValues.distance", 1000 },
        { "navigation.course.nextPoint", 0 },
        { "entertainment.jukebox.playback.volume", 0 },
        { "entertainment.jukebox.playback.state", 0 },
        { "entertainment.jukebox.playback.track", 0 },
        { "entertainment.jukebox.zones.*", 2000 },
    };
    for (size_t i = 0; i < sizeof(subs) / sizeof(subs[0]); i++) {
        if (espos_sk_subscribe(subs[i].pat, subs[i].period, on_update, NULL) <= 0) ESP_LOGW(TAG, "subscribe %s failed", subs[i].pat);
    }
    for (int i = 0; i < N_LIGHTS; i++) {
        if (espos_sk_subscribe(s_lights[i].path, 0, on_update, NULL) <= 0) ESP_LOGW(TAG, "subscribe %s failed", s_lights[i].path);
    }
    /* Gauges (#16): always subscribed, like the motor, so switching the mode on needs no restart. The meta (units, zones) comes
     * with the stream (sendMeta). A path that is also subscribed elsewhere may reach on_update twice, which does no harm. */
    for (int i = 0; i < s_cfg.n_gauges; i++) {
        if (espos_sk_subscribe(s_cfg.gauges[i].path, 1000, on_update, NULL) <= 0) ESP_LOGW(TAG, "subscribe %s failed", s_cfg.gauges[i].path);
    }
    /* Motor (#8): always subscribed, so switching the mode on needs no restart; a boat without the paths just sends nothing. */
    snprintf(s_mp_gear, sizeof(s_mp_gear), "propulsion.%s.transmission.gear", s_cfg.motor_id);
    snprintf(s_mp_rpm, sizeof(s_mp_rpm), "propulsion.%s.revolutions", s_cfg.motor_id);
    snprintf(s_mp_torque, sizeof(s_mp_torque), "propulsion.%s.engineTorque", s_cfg.motor_id);
    snprintf(s_mp_thr, sizeof(s_mp_thr), "propulsion.%s.throttle", s_cfg.motor_id);
    snprintf(s_mp_power, sizeof(s_mp_power), "%s", s_cfg.motor_power_path);
    const struct { const char *p; uint32_t period; } mp[] = {
        { s_mp_gear, 0 }, { s_mp_rpm, 500 }, { s_mp_torque, 500 }, { s_mp_thr, 0 }, { s_mp_power, 1000 },
    };
    for (size_t i = 0; i < sizeof(mp) / sizeof(mp[0]); i++) {
        if (mp[i].p[0] && espos_sk_subscribe(mp[i].p, mp[i].period, on_update, NULL) <= 0) ESP_LOGW(TAG, "subscribe %s failed", mp[i].p);
    }
}

/* ------------------------------------------------------------------------------------------------------------------
 * Motor (#8)
 * ---------------------------------------------------------------------------------------------------------------- */

/* The state machine's inputs. allow and link are read before the critical section (knob_net takes a lock). */
static void motor_in_locked(knob_motor_in_t *in, uint32_t now, bool allow, bool link)
{
    in->now_ms = now;
    in->allow_control = allow;
    in->link_ok = link;
    in->gear = (knob_gear_t)s_m.gear;
    in->gear_ms = s_m.gear_ms;
    in->max_ahead_pct = s_cfg.motor_max_ahead_pct;
    in->max_astern_pct = s_cfg.motor_max_astern_pct;
    in->idle_s = s_cfg.motor_idle_s;
    in->curve = s_cfg.motor_curve;
}

static bool motor_link(void)
{
    if (s_demo) return true;
    knob_net_status_t ns;
    knob_net_get(&ns);
    return ns.phase == KNOB_NET_ONLINE && !s_force_down;
}

/* Allowed to arm or stay armed: the mode is on the ring (switching it off mid-run neutrals and disarms, like control off) and
 * allow control is on (always in demo, where nothing is sent). */
static bool motor_allowed(void) { return s_cfg.motor_mode && (s_demo || knob_actions_is_live()); }

/* A click or press on the motor screen, from the input task (the LVGL lock is held: nothing here blocks). The model task is
 * woken so a new throttle, neutral above all, goes out at once instead of at the next 100 ms tick. */
static void motor_event(marine_ui_action_type_t kind, int dir)
{
    uint32_t now = ms_now();
    bool allow = motor_allowed(), link = motor_link();
    portENTER_CRITICAL(&s_mux);
    knob_motor_in_t in;
    motor_in_locked(&in, now, allow, link);
    if (kind == MARINE_ACT_MOTOR_TURN) knob_motor_turn(&s_motor, &in, dir);
    else if (kind == MARINE_ACT_MOTOR_LONG) knob_motor_long_press(&s_motor, &in);
    else knob_motor_double_press(&s_motor, &in);
    portEXIT_CRITICAL(&s_mux);
    if (s_model_task) xTaskNotifyGive(s_model_task);
}

static void motor_put_cb(const char *request_id, const char *state, int status_code, const char *message, void *arg)
{
    (void)request_id; (void)arg;
    if (status_code < 200 || status_code >= 300)
        ESP_LOGW(TAG, "throttle PUT: %s %d %s", state ? state : "?", status_code, message ? message : "");
}

/* The model task's part: the timers, then whatever the state machine wants sent, over the SignalK stream. */
static void motor_tick_send(uint32_t now)
{
    bool allow = motor_allowed(), link = motor_link();
    int8_t pct = 0;
    portENTER_CRITICAL(&s_mux);
    knob_motor_in_t in;
    motor_in_locked(&in, now, allow, link);
    knob_motor_state_t before = s_motor.state;
    knob_motor_tick(&s_motor, &in);
    knob_motor_why_t why = s_motor.why;
    bool disarmed = before != KNOB_MOTOR_DISARMED && s_motor.state == KNOB_MOTOR_DISARMED;
    bool send = knob_motor_take_send(&s_motor, now, &pct);
    portEXIT_CRITICAL(&s_mux);
    if (disarmed) ESP_LOGW(TAG, "motor disarmed, reason %d", (int)why);
    if (!send || s_demo) return;   /* demo: the simulation follows s_motor, nothing leaves the knob */
    char val[12];
    snprintf(val, sizeof(val), "%.2f", pct / 100.0);
    esp_err_t e = espos_sk_put(s_mp_thr, val, motor_put_cb, NULL);
    portENTER_CRITICAL(&s_mux);
    knob_motor_send_done(&s_motor, now, pct, e == ESP_OK);
    portEXIT_CRITICAL(&s_mux);
    static int8_t last_logged = 127;
    static esp_err_t last_err = ESP_OK;
    if (e != last_err || pct != last_logged) {   /* keepalives and retries repeat quietly */
        ESP_LOGI(TAG, "throttle %s -> %s (%s)", s_mp_thr, val, esp_err_to_name(e));
        last_logged = pct;
        last_err = e;
    }
}

/* ------------------------------------------------------------------------------------------------------------------
 * Snapshot
 * ---------------------------------------------------------------------------------------------------------------- */

#define RAD2DEG 57.29577951308232

#define stale_by knob_stale_by

/* The settings screen's values and read-only pages. Only while it is open: espOS status copies are cheap but not free. */
static void settings_snapshot(marine_ui_snapshot_t *s, const knob_net_status_t *ns)
{
    knob_cfg_t c;
    portENTER_CRITICAL(&s_mux);
    c = s_cfg;
    portEXIT_CRITICAL(&s_mux);
    s->setting[KNOB_SET_BRIGHTNESS] = c.brightness_pct;
    s->setting[KNOB_SET_DIM_AFTER] = (int16_t)(c.dim_after_ms / 1000);
    s->setting[KNOB_SET_DIM_LEVEL] = c.dim_level_pct;
    s->setting[KNOB_SET_OFF_AFTER] = (int16_t)(c.off_after_ms / 60000);
    s->setting[KNOB_SET_NIGHT] = c.night_mode;
    s->setting[KNOB_SET_LEDS] = c.leds_on ? 1 : 0;
    s->setting[KNOB_SET_HEADING] = c.heading_true ? 0 : 1;
    s->setting[KNOB_SET_HID_PROFILE] = c.hid_profile;
    s->setting[KNOB_SET_ALLOW_CONTROL] = c.allow_control ? 1 : 0;
    s->setting[KNOB_SET_DEMO] = s_ad_shown_off ? 0 : c.demo ? (c.demo_auto ? (c.demo_quiet ? 3 : 2) : 1) : 0;
    s->setting[KNOB_SET_MOTOR_STEPS] = c.motor_curve;
    s->setting[KNOB_SET_MOTOR_AHEAD] = c.motor_max_ahead_pct;
    s->setting[KNOB_SET_MOTOR_ASTERN] = c.motor_max_astern_pct;
    s->setting[KNOB_SET_MOTOR_IDLE] = (int16_t)c.motor_idle_s;

    espos_wifi_status_t w;
    if (espos_wifi_get_status(&w) == ESP_OK) {
        s->setup_ap_open = w.sm.portal_active;
        if (w.sm.state == ESPOS_WIFI_ST_CONNECTED) {
            strncpy(s->info_wifi, w.sm.link.ssid, sizeof(s->info_wifi) - 1);
            strncpy(s->info_ip, w.sm.ip.ip, sizeof(s->info_ip) - 1);
            s->info_rssi = w.rssi;
        }
    }
    uint32_t left = s_ap_until_ms ? s_ap_until_ms - ms_now() : 0;
    s->setup_ap_left_s = (s_ap_until_ms && (int32_t)left > 0) ? (uint16_t)(left / 1000) : 0;
    const esp_app_desc_t *app = esp_app_get_description();
    if (app) strncpy(s->info_firmware, app->version, sizeof(s->info_firmware) - 1);
    s->info_free_kb = (uint32_t)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
    s->info_uptime_s = ms_now() / 1000;
    espos_sk_server_t srv;
    if (espos_sk_get_server(&srv) == ESP_OK && srv.host[0]) {
        char port[8];
        snprintf(port, sizeof(port), ":%u", (unsigned)srv.port);
        size_t hl = strnlen(srv.host, sizeof(s->info_server) - sizeof(port)); /* a long host name is cut, the port stays */
        memcpy(s->info_server, srv.host, hl);
        memcpy(s->info_server + hl, port, strlen(port) + 1);
    }
    knob_model_status_t st;
    knob_model_get_status(&st);
    strncpy(s->info_link, st.link, sizeof(s->info_link) - 1);
    const char *t = ns->token_state;
    strncpy(s->info_token, !strcmp(t, "approved") || !strcmp(t, "open") ? "approved" : !strcmp(t, "pending") ? "waiting"
                           : t[0] ? t : "none", sizeof(s->info_token) - 1);
    s->info_allow_control = knob_actions_is_live();
}

#define DEG2RAD 0.017453292519943295

static void demo_feed(uint32_t now)
{
    portENTER_CRITICAL(&s_mux);
    knob_demo_step(&s_dm, now);
    s_m.heading_true = s_dm.heading_deg * DEG2RAD;
    s_m.heading_mag = s_m.heading_true;
    s_m.heading_true_ms = s_m.heading_mag_ms = now;
    s_m.ap_known = true;
    s_m.ap_engaged = s_dm.engaged;
    if (!s_dm.engaged) s_m.ap_state = KNOB_AP_STANDBY;
    s_m.wind_awa_rad = (-42.0 + 4.0 * sin(now / 7000.0)) * DEG2RAD;
    s_m.wind_ms = now;
    s_m.ap_has_target = true;
    s_m.ap_target_rad = s_dm.target_deg * DEG2RAD;
    s_m.ap_ms = now;
    s_m.anchor_seen = true;
    s_m.anchor_on = s_dm.anchor_down;
    s_m.anchor_max_m = s_dm.radius_m;
    s_m.anchor_curr_m = s_dm.anchor_dist_m;
    s_m.anchor_bearing_rad = s_dm.anchor_bearing_deg * DEG2RAD;
    s_m.anchor_ms = now;
    snprintf(s_m.alarm_state, sizeof(s_m.alarm_state), "%s", knob_demo_dragging(&s_dm) ? "alarm" : "");
    s_m.gps_known = s_m.gps_fix = true;
    s_m.pos_valid = true;
    s_m.pos_ms = now;
    for (int i = 0; i < N_LIGHTS && i < KNOB_DEMO_LIGHTS; i++) {
        s_m.light[i] = s_dm.light[i] ? 1 : 0;
        s_m.light_pct[i] = !s_dm.light[i] ? 0 : s_lights[i].onoff ? 100 : s_dm.level[i];
    }
    s_m.light_ms = now;
    if (s_m.vol_master < 0) {
        s_m.vol_master = 40;
        s_m.play_state = MARINE_PLAY_PLAYING;
        snprintf(s_m.track, sizeof(s_m.track), "Sea Shanty No. 2");
        snprintf(s_m.artist, sizeof(s_m.artist), "Demo Crew");
    }
    s_m.vol_master_ms = now;
    {
        static uint32_t last;
        if (s_demo_pos_ms < 0) s_demo_pos_ms = 53000;
        if (s_m.play_state == MARINE_PLAY_PLAYING && last) s_demo_pos_ms = (s_demo_pos_ms + (int32_t)(now - last)) % 220000;
        last = now;
    }
    /* motor (#8): the gear follows the knob's throttle at once, RPM, torque and power follow its size */
    int sp = s_motor.set_pct;
    s_m.gear = (uint8_t)(sp > 0 ? KNOB_GEAR_FORWARD : sp < 0 ? KNOB_GEAR_REVERSE : KNOB_GEAR_NEUTRAL);
    s_m.gear_ms = now;
    double a = (sp < 0 ? -sp : sp) / 100.0;
    s_m.rpm_hz = a * 3000.0 / 60.0;
    s_m.torque = a * 0.8;
    s_m.thr = sp / 100.0;
    s_m.power_w = a * 4000.0;
    s_m.rpm_ms = s_m.torque_ms = s_m.thr_ms = s_m.power_ms = now;
    s_m.last_rx_ms = now;
    portEXIT_CRITICAL(&s_mux);
}

/* The UI's actions in demo mode: applied to the simulation, never sent. Anchor actions report OK so the pending screen ends. */
static void demo_action(const marine_ui_action_t *a)
{
    portENTER_CRITICAL(&s_mux);
    bool lit = false, report = false;
    switch (a->action) {
    case MARINE_ACT_AP_ENGAGE: knob_demo_engage(&s_dm, true); s_m.ap_state = KNOB_AP_AUTO; break;
    case MARINE_ACT_AP_SET_STATE: s_m.ap_state = (uint8_t)a->value; break;
    case MARINE_ACT_AP_STANDBY: knob_demo_engage(&s_dm, false); s_m.ap_state = KNOB_AP_STANDBY; break;
    case MARINE_ACT_AP_SET_CTS: knob_demo_set_target(&s_dm, (float)a->value); break;
    case MARINE_ACT_ANCHOR_SET_RADIUS: knob_demo_set_radius(&s_dm, (uint16_t)a->value); report = s_dm.anchor_down; break;
    case MARINE_ACT_ANCHOR_DROP:
    case MARINE_ACT_ANCHOR_MOVE_DROP: knob_demo_drop(&s_dm, 0); report = true; break;
    case MARINE_ACT_ANCHOR_RAISE: knob_demo_raise(&s_dm); report = true; break;
    case MARINE_ACT_DIMMER_TOGGLE_POWER:
        if (a->value >= 0 && a->value < KNOB_DEMO_LIGHTS) knob_demo_set_light(&s_dm, (int)a->value, !s_dm.light[a->value]);
        lit = true;
        break;
    case MARINE_ACT_DIMMER_SET_LEVEL: knob_demo_set_level(&s_dm, (int)a->meta, (int)a->value); lit = true; break;
    case MARINE_ACT_VOL_SET: if (a->meta == 0) s_m.vol_master = (int16_t)a->value; break;
    case MARINE_ACT_VOL_CONTROL:
        if (a->value == MARINE_VOL_PLAY) s_m.play_state = MARINE_PLAY_PLAYING;
        else if (a->value == MARINE_VOL_PAUSE) s_m.play_state = MARINE_PLAY_PAUSED;
        break;
    default: break;
    }
    portEXIT_CRITICAL(&s_mux);
    if (a->action == MARINE_ACT_ANCHOR_SET_RADIUS) knob_actions_set_anchor_radius((uint16_t)a->value);
    if (report) hook_action_result(MARINE_RESULT_OK);
    (void)lit;
}

/* A firmware update being installed: 0 no, 1 downloading, 2 finished (restarts in a moment, or it failed). From espOS's events,
 * espos_ota_busy() alone also covers the daily check. */
static volatile uint8_t s_updating;
static void on_update_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base; (void)data;
    s_updating = id == ESPOS_EVENT_UPDATE_STARTED ? 1 : s_updating ? 2 : 0;
}

static void build_snapshot(marine_ui_snapshot_t *s, uint32_t now)
{
    model_t m;
    knob_motor_t mo;
    portENTER_CRITICAL(&s_mux);
    m = s_m;
    mo = s_motor;
    portEXIT_CRITICAL(&s_mux);

    knob_net_status_t ns;
    knob_net_get(&ns);

    s->now_ms = now;
    s->control_on_seq = s_control_on_seq;
    if (marine_ui_get_active_mode() == MARINE_MODE_SETTINGS) settings_snapshot(s, &ns);
    s->fx_glass_enabled = true;
    s->fx_glow_enabled = true;
    s->fx_ring_pulse_enabled = true;
    s->alarm_ack_return_with_badge = true;

    /* System screen from the real network phase. */
    if (s_bypass_net) {
        s->system_screen = MARINE_SCREEN_OPERATIONAL;
    } else {
        switch (ns.phase) {
        case KNOB_NET_PORTAL:
            s->system_screen = MARINE_SCREEN_WIFI_PORTAL;
            strncpy(s->setup_ap_ssid, ns.portal_ssid, sizeof(s->setup_ap_ssid) - 1);
            break;
        case KNOB_NET_PAIRING:
            s->system_screen = MARINE_SCREEN_PAIRING;
            strncpy(s->device_name, ns.hostname, sizeof(s->device_name) - 1);
            break;
        case KNOB_NET_FAILED: s->system_screen = MARINE_SCREEN_CANNOT_CONNECT; break;
        case KNOB_NET_ONLINE:
            s->system_screen = MARINE_SCREEN_OPERATIONAL;
            s_token_verified = true;
            break;
        default:
            /* The splash shows the phases until the token is verified, then the last mode opens (CONNECTING until the first
             * data) and stays when the link drops later (LINK LOST). */
            s->system_screen = knob_boot_show_mode(ns.phase == KNOB_NET_LINK, &s_token_verified) ? MARINE_SCREEN_OPERATIONAL
                                                                                                  : MARINE_SCREEN_BOOT;
            break;
        }
        strncpy(s->boot_phase, ns.text, sizeof(s->boot_phase) - 1);
        s->boot_progress_pct = ns.progress;
        /* HOME (#19) needs Home Assistant, not SignalK: with HOME on screen and its link set up, the mode shows as soon as
         * Wi-Fi is up, whatever the SignalK server does. Its own overlay covers a missing Home Assistant. */
        if (s->system_screen != MARINE_SCREEN_OPERATIONAL && s->system_screen != MARINE_SCREEN_WIFI_PORTAL && s_home_started &&
            marine_ui_get_active_mode() == MARINE_MODE_HOME) {
            s->system_screen = MARINE_SCREEN_OPERATIONAL;
        }
        /* No SignalK (knob.signalk off): no splash, pairing or NO SERVER. Only the setup access point is a screen of its own,
         * the modes left (HOME, USB, settings) cover the rest. */
        if (s_no_sk && s->system_screen != MARINE_SCREEN_WIFI_PORTAL) s->system_screen = MARINE_SCREEN_OPERATIONAL;
        s->signalk_off = s_no_sk;
    }

    /* Night palette: follows environment.mode, default day until the first value. */
    bool night = m.night_known && m.night;
    if (s_night_override == 1) night = true;
    else if (s_night_override == 2) night = false;
    s->night_palette = night;
    knob_power_set_night(night);

    /* Link */
    bool online = ns.phase == KNOB_NET_ONLINE && !s_force_down;
    s->signalk_connected = s_bypass_net ? !s_force_down : online;
    s->last_data_ms = m.last_rx_ms;

    /* Heading: true by default, magnetic as the fallback. */
    bool true_ok = m.heading_true_ms != 0 && !stale_by(now, m.heading_true_ms, m.to_heading_true);
    bool mag_ok = m.heading_mag_ms != 0 && !stale_by(now, m.heading_mag_ms, m.to_heading_mag);
    bool use_true = s_cfg.heading_true ? (true_ok || !mag_ok) : (!mag_ok && true_ok ? true : false);
    double hd = use_true ? m.heading_true : m.heading_mag;
    uint32_t hms = use_true ? m.heading_true_ms : m.heading_mag_ms;
    hd *= RAD2DEG;
    if (hd < 0) hd += 360.0;
    if (hd >= 360.0) hd -= 360.0;
    s->heading_ref = use_true ? 'T' : 'M';
    s->heading_deg = (float)hd;
    s->heading_updated_ms = hms;
    s->heading_timeout_ms = use_true ? m.to_heading_true : m.to_heading_mag;

    /* Autopilot: from the REST poll. In standby with no target the dial starts from the current heading. */
    s->ap_engaged = m.ap_known && m.ap_engaged;
    s->ap_state_updated_ms = m.ap_ms;
    s->ap_state_timeout_ms = T_AP;
    double ct = m.ap_has_target ? m.ap_target_rad * RAD2DEG : hd;
    if (ct < 0) ct += 360.0;
    if (ct >= 360.0) ct -= 360.0;
    s->cts_deg = (float)ct;
    s->cts_updated_ms = m.ap_ms;
    s->cts_timeout_ms = T_AP;

    /* Wind and route (#7). The pilot state comes with the poll. */
    s->ap_state = m.ap_known ? m.ap_state : KNOB_AP_UNKNOWN;
    s->wind_awa_deg = (float)(m.wind_awa_rad * RAD2DEG);
    s->wind_updated_ms = m.wind_ms;
    s->wind_timeout_ms = T_HEADING;
    s->wind_target_valid = m.wind_tgt_ms != 0;
    s->wind_target_deg = (float)(m.wind_tgt_rad * RAD2DEG);
    s->wind_adjust_supported = false; /* until signalk-autopilot takes target changes in wind (docs/plans/issue-7) */
    snprintf(s->route_wpt, sizeof(s->route_wpt), "%s", m.crs_next ? "WAYPOINT" : "");
    double rb = m.crs_brg_rad * RAD2DEG;
    if (rb < 0) rb += 360.0;
    s->route_brg_deg = (float)rb;
    s->route_dist_nm = (float)(m.crs_dist_m / 1852.0);
    s->route_xte_m = (float)m.xte_m;
    s->route_updated_ms = m.crs_ms;
    s->route_timeout_ms = 10000;

    /* Telemetry this boat does not publish: updated 0 with a timeout shows --- . */
    s->rudder_updated_ms = 0; s->rudder_timeout_ms = T_HEADING;
    s->depth_updated_ms = 0; s->depth_timeout_ms = 10000;
    s->voltage_updated_ms = 0; s->voltage_timeout_ms = 30000;
    s->gps_3d_fix = m.gps_known && m.gps_fix;
    s->gps_updated_ms = now; s->gps_timeout_ms = 0;

    /* Anchor watch (hoekens-anchor-alarm). Not armed: nothing to go stale. */
    s->anchor_dropped = m.anchor_on;
    s->anchor_radius_m = (m.anchor_on && m.anchor_max_m > 0) ? (uint16_t)lroundf(m.anchor_max_m) : knob_actions_anchor_radius();
    s->anchor_dist_m = m.anchor_curr_m;
    double br = m.anchor_bearing_rad * RAD2DEG;
    if (br < 0) br += 360.0;
    s->anchor_bearing_deg = (float)br;
    s->anchor_updated_ms = m.anchor_on ? m.anchor_ms : now;
    s->anchor_timeout_ms = m.anchor_on ? m.to_anchor : 0;

    /* Alarm: the plugin's notification, or an injected one (bench). */
    marine_alarm_type_t alarm = MARINE_ALARM_NONE;
    if (!strcmp(m.alarm_state, "alarm") || !strcmp(m.alarm_state, "emergency")) alarm = MARINE_ALARM_ANCHOR_DRAG;
    if (s_alarm_inject) alarm = (marine_alarm_type_t)s_alarm_inject;
    /* GPS lost: the anchor watch is armed but the position has gone stale or the fix is gone. Not within the first 45 s after
     * boot, the subscriptions need a moment. A drag alarm takes precedence. */
    if (alarm == MARINE_ALARM_NONE &&
        knob_gps_lost(m.anchor_on, now, T_BOOT_GRACE, m.pos_valid, m.pos_ms, T_GPS_LOST, m.gps_known, m.gps_fix)) {
        alarm = MARINE_ALARM_GPS_LOST;
    }
    int acked = s_acked, keep = knob_alarm_ack_keep((int)alarm, acked);
    if (keep != acked) s_acked = keep;
    s->active_alarm = alarm;
    s_last_alarm = (int)alarm;
    s->alarm_acknowledged = alarm != MARINE_ALARM_NONE && keep == (int)alarm;
    s->action_result = s_action_result;
    s->action_result_seq = s_action_result_seq;

    /* Lights */
    s->dimmer_group_count = N_LIGHTS;
    for (int i = 0; i < N_LIGHTS && i < MARINE_MAX_DIMMER_GROUPS; i++) {
        marine_dimmer_group_t *g = &s->dimmer_groups[i];
        memset(g, 0, sizeof(*g));
        strncpy(g->name, s_lights[i].name, sizeof(g->name) - 1);
        g->onoff_only = s_lights[i].onoff;
        g->on = m.light[i] == 1;
        g->level_pct = g->on ? m.light_pct[i] : 0;
    }
    s->dimmer_updated_ms = m.light_ms;
    s->dimmer_timeout_ms = 0;

    /* Volume: target 0 is the master volume (event driven, never stale by age), then the zones (republished every 2 s). */
    s->music_mode = knob_model_mode_enabled(MARINE_MODE_MUSIC);   /* the SignalK modes are off while knob.signalk is off */
    s->ap_mode = knob_model_mode_enabled(MARINE_MODE_AUTOPILOT);
    s->lights_mode = knob_model_mode_enabled(MARINE_MODE_DIMMER);
    s->anchor_mode = knob_model_mode_enabled(MARINE_MODE_ANCHOR_WATCH);
    s->usb_mode = s_cfg.usb_mode;
    marine_vol_target_t *t = &s->vol_targets[0];
    memset(t, 0, sizeof(*t));
    strcpy(t->name, "MASTER");
    t->pct = m.vol_master >= 0 ? (uint8_t)m.vol_master : 0;
    t->connected = true;
    t->updated_ms = m.vol_master >= 0 ? m.vol_master_ms : 0;
    t->timeout_ms = 0;
    int nt = 1;
    for (int i = 0; i < MARINE_MAX_VOL_ZONES; i++) {
        if (!m.zone[i].id[0]) continue;
        t = &s->vol_targets[nt++];
        memset(t, 0, sizeof(*t));
        const char *zn = m.zone[i].name[0] ? m.zone[i].name : m.zone[i].id; /* a long id is cut to the name field */
        size_t zl = strnlen(zn, sizeof(t->name) - 1);
        memcpy(t->name, zn, zl);
        t->name[zl] = '\0';
        t->pct = m.zone[i].vol >= 0 ? (uint8_t)m.zone[i].vol : 0;
        t->connected = m.zone[i].connected;
        t->muted = m.zone[i].muted;
        t->updated_ms = m.zone[i].vol >= 0 ? m.zone[i].vol_ms : 0;
        t->timeout_ms = 10000;
    }
    s->vol_target_count = (uint8_t)nt;
    s->play_state = m.play_state;

    /* Gauges (#16): the demo simulates its four pages, whatever paths are set */
    s->gauge_mode = knob_model_mode_enabled(MARINE_MODE_GAUGE);
    s->gauge_count = (uint8_t)(s_demo ? KNOB_GAUGE_MAX : (s_cfg.n_gauges < KNOB_GAUGE_MAX ? s_cfg.n_gauges : KNOB_GAUGE_MAX));
    for (int i = 0; i < s->gauge_count; i++) {
        static knob_gauge_src_t g;   /* model task only, off its stack */
        if (s_demo) {
            knob_gauge_demo(&s_gauge[i], i, now);
            g = s_gauge[i];
        } else {
            portENTER_CRITICAL(&s_mux);
            g = s_gauge[i];
            portEXIT_CRITICAL(&s_mux);
        }
        knob_gauge_view(&g, s_demo ? knob_gauge_demo_path(i) : s_cfg.gauges[i].path, s_demo ? "" : s_cfg.gauges[i].name, now,
                        &s->gauges[i]);
    }

    /* Home Assistant (#19) */
    s->home_mode = s_cfg.home_mode;
    s->home_count = (uint8_t)s_home_n;
    {
        static knob_home_ent_t he;   /* model task only, off its stack */
        char unit[12];
        for (int i = 0; i < s_home_n; i++) {
            portENTER_CRITICAL(&s_mux);
            he = s_home[i];
            memcpy(unit, s_home_unit, sizeof(unit));
            portEXIT_CRITICAL(&s_mux);
            knob_home_view(&he, s_demo ? "" : s_hcfg.names[i], unit, &s->home[i]);
        }
    }
    if (s_demo) {
        s->home_link = MARINE_HOME_ONLINE;
    } else if (!s_home_started) {
        s->home_link = s_home_locked ? MARINE_HOME_TOKEN_REFUSED : MARINE_HOME_NOT_SET_UP;
    } else {
        knob_ha_status_t hs;
        knob_ha_status(&hs);
        s->home_link = hs.state == KNOB_HA_ONLINE ? MARINE_HOME_ONLINE
                     : hs.state == KNOB_HA_AUTH_FAILED ? MARINE_HOME_TOKEN_REFUSED
                     : hs.state == KNOB_HA_OFF ? MARINE_HOME_NOT_SET_UP : MARINE_HOME_CONNECTING;
    }
    s->home_fail_seq = s_home_fail_seq;
    s->home_fail_page = s_home_fail_page;

    /* Motor (#8) */
    s->motor_mode = knob_model_mode_enabled(MARINE_MODE_MOTOR);
    s->motor_state = (uint8_t)mo.state;
    s->motor_set_pct = mo.set_pct;
    s->motor_limit_warning = mo.limit_warning;
    s->motor_limit_lifted = mo.limit_lifted;
    s->motor_max_ahead_pct = s_cfg.motor_max_ahead_pct;
    s->motor_max_astern_pct = s_cfg.motor_max_astern_pct;
    s->motor_why = (uint8_t)mo.why;
    s->motor_why_ms = mo.why_ms;
    s->motor_confirm_ms = mo.confirm_ms;
    s->motor_gear = m.gear;
    s->motor_gear_ms = m.gear_ms;
    s->motor_rpm = (float)(m.rpm_hz * 60.0);
    s->motor_rpm_ms = m.rpm_ms;
    s->motor_torque_pct = (float)(m.torque * 100.0);
    s->motor_torque_ms = m.torque_ms;
    s->motor_power_w = (float)m.power_w;
    s->motor_power_ms = s_mp_power[0] ? m.power_ms : 0;
    s->motor_reported_pct = (float)(m.thr * 100.0);
    s->motor_reported_ms = m.thr_ms;
    memcpy(s->track, m.track, sizeof(s->track));
    memcpy(s->artist, m.artist, sizeof(s->artist));
    s->track_pos_s = -1; /* no SignalK source yet (verify: signalk-jukebox), the demo sets it */

    s->usb_host_enumerated = usb_dev_host_present(); /* a host on the cable: the USB-HID mode is offered on the ring */
    s->hid_profile = knob_hid_profile();
    s->updating = s_updating != 0;
    if (s_updating == 2 && !espos_ota_busy()) s_updating = 0; /* ended without a restart: the install failed */
    if (!s->device_name[0]) strncpy(s->device_name, ns.hostname, sizeof(s->device_name) - 1);

    if (s_demo) {
        /* No SignalK: the mode screens show the simulation, also while the setup access point runs. */
        s->system_screen = MARINE_SCREEN_OPERATIONAL;
        s->signalk_connected = !s_force_down;
        s->demo = true;
        portENTER_CRITICAL(&s_mux);
        s->rudder_deg = s_dm.rudder_deg;
        s->depth_m = s_dm.depth_m;
        s->voltage_v = s_dm.voltage_v;
        portEXIT_CRITICAL(&s_mux);
        s->rudder_updated_ms = s->depth_updated_ms = s->voltage_updated_ms = now;
        s->track_pos_s = s_demo_pos_ms >= 0 ? s_demo_pos_ms / 1000 : -1;
        if (ad_active()) {
            /* Automatic demo (#10): dimmable lights, a USB host on the cable, the HID profile in memory only. */
            static const char *const names[] = { "SALOON", "COCKPIT", "DECK" };
            portENTER_CRITICAL(&s_mux);
            s->dimmer_group_count = 3;
            for (int i = 0; i < 3; i++) {
                marine_dimmer_group_t *g = &s->dimmer_groups[i];
                memset(g, 0, sizeof(*g));
                strncpy(g->name, names[i], sizeof(g->name) - 1);
                g->onoff_only = i == 2;
                g->on = s_dm.light[i];
                g->level_pct = g->on ? (g->onoff_only ? 100 : s_dm.level[i]) : 0;
            }
            portEXIT_CRITICAL(&s_mux);
            s->dimmer_updated_ms = now;
            s->usb_host_enumerated = true;
            s->hid_profile = (usb_hid_profile_t)s_ad_hid;
            s->ap_mode = s->lights_mode = s->anchor_mode = s->music_mode = s->usb_mode = true; /* the tour visits them all */
            uint32_t b = s_ad_boot_ms;
            if (b) {
                /* The simulated boot: the splash with the phases a real knob goes through, then the mode screen. */
                uint32_t e = now - b;
                if (e < 6000) {
                    s->system_screen = MARINE_SCREEN_BOOT;
                    const char *ph = e < 1800 ? "WI-FI" : e < 4000 ? "SIGNALK" : "TOKEN";
                    strncpy(s->boot_phase, ph, sizeof(s->boot_phase) - 1);
                    s->boot_progress_pct = (uint8_t)(e * 100 / 6000);
                } else {
                    s_ad_boot_ms = 0;
                }
            }
        }
    }
}

static void model_task(void *arg)
{
    static marine_ui_snapshot_t snap; /* big, keep it off the stack */
    memset(&snap, 0, sizeof(snap));
    for (;;) {
        s_loop_ms = ms_now();
        s_phase = 1;
        motor_tick_send(ms_now());
        if (s_demo) demo_feed(ms_now());
        build_snapshot(&snap, ms_now());
        marine_ui_mode_t mode = marine_ui_get_active_mode();
        if (s_boot_hid) {
            /* USB-HID was the last mode: switch to it once a USB host shows up within the boot window (ui-design 3.4). */
            uint32_t now = ms_now();
            if (knob_boot_hid(true, snap.usb_host_enumerated, now, T_BOOT_HID, mode != s_boot_mode)) {
                lv_port_lock();
                marine_ui_set_mode(MARINE_MODE_USB_HID);
                lv_port_unlock();
                mode = MARINE_MODE_USB_HID;
                s_boot_hid = false;
                ESP_LOGI(TAG, "boot mode USB-HID, host present");
            } else if (now >= T_BOOT_HID || mode != s_boot_mode) {
                s_boot_hid = false;
            }
        }
        if (s_ap_until_ms && (int32_t)(ms_now() - s_ap_until_ms) >= 0) setup_ap(false);
        if (!knob_model_mode_enabled(mode) && !ad_active()) {
            /* the mode on screen was switched off (web page or API): go to the first one that is on */
            mode = first_enabled_mode();
            lv_port_lock();
            marine_ui_set_mode(mode);
            lv_port_unlock();
        }
        knob_power_apply_snapshot(&snap, mode);
        /* a HID device only while the USB-HID mode is on screen, never in the automatic demo */
        usb_dev_set_hid(mode == MARINE_MODE_USB_HID && !ad_active());
        s_phase = 2;
        lv_port_lock();
        s_phase = 3;
        marine_ui_apply_snapshot(&snap);
        lv_port_unlock();
        s_apply_done_ms = ms_now();
        s_phase = 4;
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100)); /* or sooner, when a motor click or press wants out (motor_event) */
    }
}

/* ------------------------------------------------------------------------------------------------------------------
 * Adapters, on the worker task: they may block on HTTP.
 * ---------------------------------------------------------------------------------------------------------------- */

/* ------------------------------------------------------------------------------------------------------------------
 * Public API
 * ---------------------------------------------------------------------------------------------------------------- */

/* What the adapters call back into the model for. */
static void hook_get_view(knob_actions_view_t *v)
{
    portENTER_CRITICAL(&s_mux);
    memcpy(v->light, s_m.light, sizeof(v->light));
    v->anchor_on = s_m.anchor_on;
    v->anchor_max_m = s_m.anchor_max_m;
    v->pos_valid = s_m.pos_valid;
    v->lat = s_m.lat;
    v->lon = s_m.lon;
    v->pos_ms = s_m.pos_ms;
    v->ap_has_target = s_m.ap_known && s_m.ap_has_target;
    v->ap_target_deg = (float)(s_m.ap_target_rad * 57.29577951308232);
    v->zone_names_wanted = false;
    for (int i = 0; i < MARINE_MAX_VOL_ZONES && i < 4; i++) {
        memcpy(v->zone_id[i], s_m.zone[i].id, sizeof(v->zone_id[i]));
        if (s_m.zone[i].id[0] && !s_m.zone[i].name[0]) v->zone_names_wanted = true;
    }
    portEXIT_CRITICAL(&s_mux);
}

static void hook_zone_name(const char *id, const char *name)
{
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < MARINE_MAX_VOL_ZONES; i++) {
        if (s_m.zone[i].id[0] && !strcmp(s_m.zone[i].id, id)) {
            snprintf(s_m.zone[i].name, sizeof(s_m.zone[i].name), "%s", name);
            for (char *q = s_m.zone[i].name; *q; q++) if (*q >= 'a' && *q <= 'z') *q = (char)(*q - 32);
        }
    }
    portEXIT_CRITICAL(&s_mux);
}

static void hook_set_autopilot(bool engaged, bool has_target, double target_rad, const char *state)
{
    portENTER_CRITICAL(&s_mux);
    s_m.ap_known = true;
    s_m.ap_engaged = engaged;
    s_m.ap_has_target = has_target;
    s_m.ap_target_rad = target_rad;
    s_m.ap_ms = ms_now();
    s_m.ap_state = (uint8_t)knob_ap_state_resolve(state, engaged);
    portEXIT_CRITICAL(&s_mux);
}

static bool hook_alarm_injected(void) { return s_alarm_inject != 0; }

static void hook_action_result(uint8_t code)
{
    s_action_result = code;
    uint16_t seq = (uint16_t)(s_action_result_seq + 1);
    s_action_result_seq = seq ? seq : 1; /* 0 stays "none yet" */
}

static void hook_autopilot_id(char *out, size_t n)
{
    portENTER_CRITICAL(&s_mux);
    snprintf(out, n, "%s", s_cfg.autopilot_id);
    portEXIT_CRITICAL(&s_mux);
}

static const knob_actions_hooks_t s_hooks = {
    .get_view = hook_get_view,
    .set_autopilot = hook_set_autopilot,
    .alarm_injected = hook_alarm_injected,
    .action_result = hook_action_result,
    .autopilot_id = hook_autopilot_id,
    .zone_name = hook_zone_name,
};

static volatile int s_mode_to_save;

static void save_mode_async(void *arg)
{
    (void)arg;
    if (s_mode_to_save == MARINE_MODE_SETTINGS) return; /* a boot never opens the settings */
    knob_config_save_last_mode(s_mode_to_save, s_mode_to_save == MARINE_MODE_USB_HID);
}

/* A setting from the settings screen, stored on the LVGL task (internal RAM stack, may write flash). arg packs the item in the
 * high half and the value in the low half. */
static void setting_write_async(void *arg)
{
    uint32_t a = (uint32_t)(uintptr_t)arg;
    knob_setting_t item = (knob_setting_t)(a >> 16);
    int v = (int)(int16_t)(a & 0xFFFF);
    static const char *const night[] = { "server", "day", "night" };
    static const char *const hid[] = { "chartplotter", "media", "nav" };
    s_write_from_knob = true;
    switch (item) {
    case KNOB_SET_BRIGHTNESS: knob_config_set_int("brightness_pct", v); break;
    case KNOB_SET_DIM_AFTER: knob_config_set_int("dim_after_s", v); break;
    case KNOB_SET_DIM_LEVEL: knob_config_set_int("dim_level_pct", v); break;
    case KNOB_SET_OFF_AFTER: knob_config_set_int("off_after_min", v); break;
    case KNOB_SET_NIGHT: if (v >= 0 && v < 3) knob_config_set_str("night_mode", night[v]); break;
    case KNOB_SET_LEDS: knob_config_set_bool("leds_on", v != 0); break;
    case KNOB_SET_HEADING: knob_config_set_str("heading_source", v ? "magnetic" : "true"); break;
    case KNOB_SET_HID_PROFILE: if (v >= 0 && v < 3) knob_config_set_str("hid_profile", hid[v]); break;
    case KNOB_SET_ALLOW_CONTROL: knob_config_set_bool("allow_control", v != 0); break;
    case KNOB_SET_DEMO:
        if (v == 0 && s_demo && knob_ad_running(&s_ad)) {
            /* The automatic demo's last step: OFF is shown, not applied, and the script starts again (#10). */
            s_ad_shown_off = true;
            ESP_LOGI(TAG, "automatic demo: demo mode off shown, not applied");
            break;
        }
        knob_config_set_bool("demo_quiet", v == 3);
        knob_config_set_bool("demo_auto", v >= 2);
        knob_config_set_bool("demo", v != 0);
        break;
    case KNOB_SET_MOTOR_STEPS: {
        static const char *const curve[] = { "gentle", "normal", "quick" };
        if (v >= 0 && v < 3) knob_config_set_str("motor_curve", curve[v]);
        break;
    }
    case KNOB_SET_MOTOR_AHEAD: knob_config_set_int("motor_ahead", v); break;
    case KNOB_SET_MOTOR_ASTERN: knob_config_set_int("motor_astern", v); break;
    case KNOB_SET_MOTOR_IDLE: knob_config_set_int("motor_idle_s", v); break;
    case KNOB_SET_MODES: {
        /* MODES page: the item in the high byte (knob_modes_page order), on or off in the low one */
        static const char *const keys[KNOB_MODES_PAGE_COUNT] = { "ap_mode", "lights_mode", "anchor_mode", "music_mode",
                                                                 "motor_mode", "usb_mode", "gauge_mode", "home_mode" };
        int i = (v >> 8) & 0xFF;
        if (i < KNOB_MODES_PAGE_COUNT) knob_config_set_bool(keys[i], (v & 1) != 0);
        break;
    }
    default: break;
    }
    s_write_from_knob = false;
}

static void queue_setting(knob_setting_t item, int value)
{
    lv_async_call(setting_write_async, (void *)(uintptr_t)(((uint32_t)item << 16) | ((uint32_t)value & 0xFFFF)));
}

/* Reset setup: forget the Wi-Fi networks and the SignalK token, then restart into the setup access point. LVGL task. */
static void reset_setup_async(void *arg)
{
    (void)arg;
    ESP_LOGW(TAG, "reset setup: Wi-Fi and pairing cleared, restarting");
    knob_config_clear_wifi();
    espos_sk_forget_token();
    vTaskDelay(pdMS_TO_TICKS(300)); /* let the log line out */
    esp_restart();
}

static void setup_ap(bool open)
{
    if (open) {
        if (espos_wifi_portal_open(true) == ESP_OK) s_ap_until_ms = ms_now() + T_SETUP_AP;
        ESP_LOGI(TAG, "setup access point opened from the knob for 10 min");
    } else if (s_ap_until_ms) {
        s_ap_until_ms = 0;
        espos_wifi_portal_auto();
        ESP_LOGI(TAG, "setup access point back to automatic");
    }
}

void knob_model_action_cb(const marine_ui_action_t *act, void *ctx)
{
    (void)ctx;
    /* Backlight and LED actions are cheap and must not wait behind a slow HTTP call: do them right here. The LVGL lock is
     * held by the caller, so nothing here may take it or block. */
    switch (act->action) {
    case MARINE_ACT_POWER_SET_BACKLIGHT: knob_power_set_backlight((uint8_t)act->value); return;
    case MARINE_ACT_ALARM_LED_PULSE: knob_power_led_alarm(act->value ? KNOB_LED_ALARM_FAST : KNOB_LED_ALARM_OFF); return;
    case MARINE_ACT_ALARM_LED_SLOW_PULSE: knob_power_led_alarm(act->value ? KNOB_LED_ALARM_SLOW : KNOB_LED_ALARM_OFF); return;
    case MARINE_ACT_MODE_CHANGED:
        if (ad_active()) return; /* the automatic demo writes nothing to flash */
        /* The input task that calls this has its stack in PSRAM, where a flash write must not run. The LVGL task's stack is
         * in internal RAM, so the write is handed to it. */
        s_mode_to_save = (int)act->value;
        lv_async_call(save_mode_async, NULL);
        return;
    case MARINE_ACT_SETTING_SET: queue_setting((knob_setting_t)act->value, (int)act->meta); return;
    case MARINE_ACT_SETTING_PREVIEW:
        if (act->value == KNOB_SET_BRIGHTNESS) knob_power_set_brightness((uint8_t)act->meta);
        return;
    case MARINE_ACT_SETUP_AP: setup_ap(act->value != 0); return;
    case MARINE_ACT_SYS_FACTORY_RESET: lv_async_call(reset_setup_async, NULL); return;
    case MARINE_ACT_HID_NEXT_PROFILE: /* stored, so it survives a restart. The change applies through the watcher. */
        if (ad_active()) { s_ad_hid = (uint8_t)((s_ad_hid + 1) % HID_PROFILE_COUNT); return; } /* automatic demo: memory only */
        queue_setting(KNOB_SET_HID_PROFILE, (knob_hid_profile() + 1) % HID_PROFILE_COUNT);
        return;
    case MARINE_ACT_MOTOR_TURN: motor_event(MARINE_ACT_MOTOR_TURN, (int)act->value); return;
    case MARINE_ACT_MOTOR_LONG:
    case MARINE_ACT_MOTOR_ACK: motor_event(act->action, 0); return;
    case MARINE_ACT_HOME_SET:
    case MARINE_ACT_HOME_PRESS: home_action(act); return;   /* Home Assistant, or the simulation in demo mode */
    case MARINE_ACT_ALARM_ACK: s_acked = (int)act->value; break; /* and the server call below */
    default: break;
    }
    if (ad_active() && (act->action == MARINE_ACT_HID_TURN || act->action == MARINE_ACT_HID_PRESS)) return; /* no USB in the automatic demo */
    if (s_demo && act->action != MARINE_ACT_HID_TURN && act->action != MARINE_ACT_HID_PRESS) {
        demo_action(act);
        return;
    }
    knob_actions_submit(act);
}

void knob_model_set_mode(int mode)
{
    lv_port_lock();
    marine_ui_set_mode((marine_ui_mode_t)mode);
    /* Stored like a ring change. The caller (httpd) has an internal RAM stack, but the write goes the same way as the ring's. */
    s_mode_to_save = mode;
    lv_async_call(save_mode_async, NULL);
    lv_port_unlock();
}

bool knob_model_mode_enabled(int mode)
{
    switch (mode) {
    case MARINE_MODE_AUTOPILOT: return s_cfg.ap_mode && sk_allows(mode);
    case MARINE_MODE_DIMMER: return s_cfg.lights_mode && sk_allows(mode);
    case MARINE_MODE_ANCHOR_WATCH: return s_cfg.anchor_mode && sk_allows(mode);
    case MARINE_MODE_USB_HID: return s_cfg.usb_mode;
    case MARINE_MODE_MUSIC: return s_cfg.music_mode && sk_allows(mode);
    case MARINE_MODE_MOTOR: return s_cfg.motor_mode && sk_allows(mode);
    case MARINE_MODE_GAUGE: return s_cfg.gauge_mode && sk_allows(mode);
    case MARINE_MODE_HOME: return s_cfg.home_mode;
    default: return true;   /* settings */
    }
}

/* The first mode on the MODES page that is on, for a boot or an active mode that was switched off. Settings if none. */
static marine_ui_mode_t first_enabled_mode(void)
{
    for (int i = 0; i < KNOB_MODES_PAGE_COUNT; i++) {
        if (knob_model_mode_enabled(knob_modes_page[i])) return (marine_ui_mode_t)knob_modes_page[i];
    }
    return MARINE_MODE_SETTINGS;
}

void knob_model_get_status(knob_model_status_t *out)
{
    knob_net_status_t ns;
    knob_net_get(&ns);
    switch (s_no_sk ? KNOB_NET_STARTING : ns.phase) {
    case KNOB_NET_STARTING: out->link = s_no_sk ? "off" : "connecting"; break;
    case KNOB_NET_ONLINE: out->link = s_force_down ? "down" : "online"; break;
    case KNOB_NET_PORTAL: out->link = "setup"; break;
    case KNOB_NET_PAIRING: out->link = "pairing"; break;
    case KNOB_NET_FAILED: out->link = "failed"; break;
    default: out->link = "connecting"; break;
    }
    out->alarm = s_last_alarm;
    out->demo = s_demo;
}

void knob_model_restore_mode(void)
{
    int stored = knob_config_last_mode();
    s_boot_mode = (marine_ui_mode_t)knob_boot_mode(stored, MARINE_MODE_COUNT, MARINE_MODE_USB_HID, MARINE_MODE_SETTINGS);
    {
        /* A mode switched off on the MODES page is not a boot mode: the first one that is on instead. */
        static knob_cfg_t c;
        knob_config_load(&c);
        portENTER_CRITICAL(&s_mux);
        s_cfg.ap_mode = c.ap_mode; s_cfg.lights_mode = c.lights_mode; s_cfg.anchor_mode = c.anchor_mode;
        s_cfg.usb_mode = c.usb_mode; s_cfg.music_mode = c.music_mode; s_cfg.motor_mode = c.motor_mode;
        s_cfg.gauge_mode = c.gauge_mode;
        s_cfg.home_mode = c.home_mode;
        s_cfg.signalk = c.signalk;
        s_cfg.demo = c.demo;
        portEXIT_CRITICAL(&s_mux);
        if (!knob_model_mode_enabled(s_boot_mode)) s_boot_mode = first_enabled_mode();
    }    ESP_LOGI(TAG, "boot mode %d (stored %d, USB-HID last %d)", (int)s_boot_mode, stored, (int)knob_config_last_hid());
    lv_port_lock();
    marine_ui_set_mode(s_boot_mode);
    lv_port_unlock();
    s_boot_hid = knob_config_last_hid(); /* the model task switches to USB-HID if a host shows up in the boot window */
}

/* ------------------------------------------------------------------------------------------------------------------
 * Automatic demo (#10). The player runs in the input task's hook, under the LVGL port lock, so its inputs go through the
 * same marine_ui entry points as the hardware's. Only in demo mode: nothing here can reach a server.
 * ---------------------------------------------------------------------------------------------------------------- */
static void ad_turn(void *c, int dir) { (void)c; marine_ui_feed_encoder_step((int8_t)dir); }
static void ad_button(void *c, bool down) { (void)c; marine_ui_feed_button_edge(down); }
static void ad_touch(void *c, int16_t x, int16_t y, bool down) { (void)c; marine_ui_feed_touch(x, y, down); }
/* QUIET (knob.demo_quiet): no drawn inputs and no captions, for filming. The countdown stays as the start cue. */
static void ad_show(void *c, knob_ad_fx_t fx, int a, int b)
{
    (void)c;
    if (s_cfg.demo_quiet && fx != KNOB_AD_FX_COUNT && fx != KNOB_AD_FX_CLEAR) return;
    marine_ui_demo_fx((marine_demo_fx_t)fx, a, b);
}
static void ad_caption(void *c, const char *text) { (void)c; marine_ui_demo_caption(s_cfg.demo_quiet ? NULL : text); }

static bool ad_cond(void *c, int id)
{
    (void)c;
    bool r = false;
    portENTER_CRITICAL(&s_mux);
    switch (id) {
    case KNOB_AD_COND_BOOT_DONE: r = s_ad_boot_ms == 0; break;
    case KNOB_AD_COND_ENGAGED: r = s_dm.engaged; break;
    case KNOB_AD_COND_HEADING_SETTLED:
        r = s_dm.engaged && fabsf(knob_course_error(s_dm.target_deg, s_dm.heading_deg)) < 1.0f;
        break;
    case KNOB_AD_COND_ANCHOR_DROPPED: r = s_dm.anchor_down; break;
    case KNOB_AD_COND_ALARM: r = knob_demo_dragging(&s_dm); break;
    case KNOB_AD_COND_NO_ALARM: r = !knob_demo_dragging(&s_dm); break;
    default: break;
    }
    portEXIT_CRITICAL(&s_mux);
    return r;
}

static void ad_event(void *c, int id)
{
    (void)c;
    uint32_t now = ms_now();
    switch (id) {
    case KNOB_AD_EV_RESET:
        /* The start state of the script: autopilot in standby, two dimmers on (80 % and 40 %), the anchor raised with 35 m,
         * the boat swinging 17 m, music playing at 0:53 with the volume at 42 %, the USB profile on cursor keys. */
        portENTER_CRITICAL(&s_mux);
        knob_demo_init(&s_dm, now, 35);
        s_dm.swing_m = 17.0f;
        knob_demo_set_swing(&s_dm, 17.0f);
        knob_demo_set_level(&s_dm, 0, 80);
        knob_demo_set_level(&s_dm, 1, 40);
        knob_demo_set_light(&s_dm, 2, false);
        s_m.vol_master = 42;
        s_m.play_state = MARINE_PLAY_PLAYING;
        snprintf(s_m.track, sizeof(s_m.track), "Robotti humppa");
        snprintf(s_m.artist, sizeof(s_m.artist), "El\xC3\xA4kel\xC3\xA4iset");
        s_demo_pos_ms = 53000;
        s_acked = 0;
        portEXIT_CRITICAL(&s_mux);
        s_ad_hid = HID_PROFILE_NAV_KEYS;
        s_ad_shown_off = false;
        s_ad_boot_ms = 0;
        knob_actions_set_anchor_radius(35);
        marine_ui_set_mode(MARINE_MODE_AUTOPILOT);
        break;
    case KNOB_AD_EV_BOOT: s_ad_boot_ms = now | 1u; break;
    case KNOB_AD_EV_DRAG:
        portENTER_CRITICAL(&s_mux);
        knob_demo_set_swing(&s_dm, 26.0f);   /* past the 20 m circle, inside the 30 m one */
        portEXIT_CRITICAL(&s_mux);
        break;
    default: break;
    }
}

static int ad_query(void *c, knob_ad_query_t q)
{
    (void)c;
    switch (q) {
    case KNOB_AD_Q_MODE: return (int)marine_ui_get_active_mode();
    case KNOB_AD_Q_RING_OPEN: return marine_ui_ring_is_open() ? 1 : 0;
    case KNOB_AD_Q_RING_FOCUS: return (int)marine_ui_ring_focus();
    case KNOB_AD_Q_SET_INDEX: return marine_ui_settings_index();
    }
    return -1;
}

static const knob_ad_ops_t s_ad_ops = { ad_turn, ad_button, ad_touch, ad_show, ad_caption, ad_cond, ad_event, ad_query, NULL };

/* The input task's hook: real input pauses the script, commands start and stop it. */
static void autodemo_hook(uint32_t now, bool user)
{
    char cmd = s_ad_cmd;
    s_ad_cmd = 0;
    if (cmd == 'S' || (cmd == 'p' && !ad_active())) {
        if (!s_ad.script) knob_ad_init(&s_ad, knob_ad_script);
        knob_ad_start(&s_ad, now);
        apply_power();   /* never dims while it runs (the hook holds the LVGL lock) */
        ESP_LOGI(TAG, "automatic demo: running");
        return;
    }
    if (cmd == 'X' || cmd == 'p') {
        knob_ad_stop(&s_ad, &s_ad_ops);
        s_ad_boot_ms = 0;
        s_ad_shown_off = false;
        input_hook_enable(false);
        apply_power();
        ESP_LOGI(TAG, "automatic demo: stopped");
        return;
    }
    if (!ad_active()) {
        input_hook_enable(false);
        return;
    }
    if (user && knob_ad_running(&s_ad)) ESP_LOGI(TAG, "automatic demo: paused by real input, again after 60 s idle");
    if (user) knob_ad_user_input(&s_ad, now, &s_ad_ops);
    knob_ad_tick(&s_ad, now, &s_ad_ops);
}

void knob_model_autodemo_toggle(void)
{
    if (!s_cfg_loaded) {
        /* Early in the boot it is not known yet whether demo mode is on (a serial p right after a reset): later. */
        s_ad_toggle_held = true;
        return;
    }
    if (!s_demo) {
        /* Not in demo mode: switch it on with the automatic tour, QUIET kept if it is set. The knob restarts into it. */
        ESP_LOGW(TAG, "automatic demo: demo mode on, restarting");
        lv_port_lock();
        queue_setting(KNOB_SET_DEMO, s_cfg.demo_quiet ? 3 : 2);
        lv_port_unlock();
        return;
    }
    s_ad_cmd = 'p';
    input_hook_enable(true);
}

void knob_model_command(char c)
{
    switch (c) {
    case 'a': s_alarm_inject = MARINE_ALARM_ANCHOR_DRAG; s_acked = 0; break;
    case 'g': s_alarm_inject = MARINE_ALARM_GPS_LOST; s_acked = 0; break;
    case 'c': s_alarm_inject = 0; break;
    case 'x': s_force_down = !s_force_down; break;
    case 's': s_heading_frozen = !s_heading_frozen; break;
    case 'n': s_night_override = (s_night_override + 1) % 3; break;
    case 'd': s_bypass_net = !s_bypass_net; break;
    case 'l':
        knob_actions_toggle_override();
        return;
    case 'p':
        knob_model_autodemo_toggle();
        return;
    default:
        ESP_LOGI(TAG, "commands: a anchor alarm, g gps alarm, c clear, x stream down, s freeze heading, n night override, "
                      "d bypass network gating, l allow control override for this session (control now %s), "
                      "p automatic demo start or stop",
                 knob_actions_is_live() ? "ON" : "off");
        return;
    }
    ESP_LOGI(TAG, "command %c", c);
}

void knob_model_get_diag(int *phase, uint32_t *loop_age_ms, uint32_t *apply_age_ms)
{
    uint32_t n = ms_now();
    *phase = s_phase;
    *loop_age_ms = n - s_loop_ms;
    *apply_age_ms = n - s_apply_done_ms;
}

void knob_model_start(void)
{
    memset(&s_m, 0, sizeof(s_m));
    for (int i = 0; i < 8; i++) s_m.light[i] = -1;
    s_m.to_heading_true = s_m.to_heading_mag = T_HEADING;
    s_m.to_anchor = T_ANCHOR;
    s_m.vol_master = -1;
    strcpy(s_cfg.autopilot_id, "raymarineST"); /* defaults until knob_model_subscribe() loads the settings */
    s_cfg.heading_true = true;
    s_cfg.anchor_radius_m = 35;
    s_cfg.ap_mode = s_cfg.lights_mode = s_cfg.anchor_mode = s_cfg.usb_mode = s_cfg.music_mode = s_cfg.gauge_mode = true;
    s_cfg.signalk = true; /* without it the first mode shown would be USB-HID, which takes the serial port away */
    knob_motor_init(&s_motor);
    knob_ad_init(&s_ad, knob_ad_script);
    input_set_hook(autodemo_hook);
    s_cfg.motor_curve = 1;
    s_cfg.motor_max_ahead_pct = s_cfg.motor_max_astern_pct = 50;
    s_cfg.motor_idle_s = 60;
    xTaskCreateWithCaps(model_task, "model", 6144, NULL, 2, &s_model_task, MALLOC_CAP_SPIRAM); /* stack in PSRAM: internal RAM is the scarce resource */
    knob_actions_start(&s_cfg, &s_hooks);
    ESP_LOGI(TAG, "model started, allow control off until the settings are loaded");
}

/* A key of the knob namespace changed (settings page, config API, import). Runs on espOS's httpd task, whose stack is in
 * internal RAM, so it may read the settings store. The light channels stay as loaded at boot: new paths would need new
 * subscriptions, and this server closes the stream on an unsubscribe (ARCHITECTURE.md section 9). */
static void restart_cb(void *arg)
{
    (void)arg;
    esp_restart();
}

static int night_override_of(uint8_t night_mode) { return night_mode == 1 ? 2 : night_mode == 2 ? 1 : 0; }

/* Applies the settings that act outside the model (backlight, LEDs, HID, night). Not under any model lock: it may take the
 * LVGL lock. */
static void apply_device_settings(const knob_cfg_t *cfg)
{
    knob_power_set_brightness(cfg->brightness_pct);
    knob_power_set_leds(cfg->leds_on);
    knob_hid_set_profile((usb_hid_profile_t)cfg->hid_profile);
    s_night_override = night_override_of(cfg->night_mode);
    lv_port_lock();
    apply_power();
    lv_port_unlock();
}

/* A key of the knob namespace changed (settings page, config API, import, or the knob's settings screen). Runs on the
 * writer's task: espOS's httpd task or, for the settings screen, the LVGL task. Both have internal RAM stacks, so it may read
 * the settings store. The light channels stay as loaded at boot: new paths would need new subscriptions, and this server
 * closes the stream on an unsubscribe (ARCHITECTURE.md section 9). The mutex only covers the load and the copy, never the
 * LVGL lock, so a write from the LVGL task cannot wait on an httpd change that waits for the LVGL task. */
static void on_config_key(const char *key)
{
    static SemaphoreHandle_t lock;
    static knob_cfg_t cfg;
    if (!lock) lock = xSemaphoreCreateMutex();
    if (!lock) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    knob_config_load(&cfg);
    knob_cfg_t now = cfg; /* the copy applied below, after the mutex is released */
    portENTER_CRITICAL(&s_mux);
    bool was_allowed = s_cfg.allow_control;
    s_cfg.allow_control = cfg.allow_control;
    memcpy(s_cfg.autopilot_id, cfg.autopilot_id, sizeof(s_cfg.autopilot_id));
    s_cfg.heading_true = cfg.heading_true;
    s_cfg.anchor_radius_m = cfg.anchor_radius_m;
    s_cfg.dim_after_ms = cfg.dim_after_ms;
    s_cfg.dim_level_pct = cfg.dim_level_pct;
    s_cfg.off_after_ms = cfg.off_after_ms;
    s_cfg.brightness_pct = cfg.brightness_pct;
    s_cfg.night_mode = cfg.night_mode;
    s_cfg.leds_on = cfg.leds_on;
    s_cfg.hid_profile = cfg.hid_profile;
    s_cfg.demo = cfg.demo;
    s_cfg.demo_auto = cfg.demo_auto;
    s_cfg.demo_quiet = cfg.demo_quiet;
    s_cfg.music_mode = cfg.music_mode;
    s_cfg.ap_mode = cfg.ap_mode;
    s_cfg.lights_mode = cfg.lights_mode;
    s_cfg.anchor_mode = cfg.anchor_mode;
    s_cfg.usb_mode = cfg.usb_mode;
    s_cfg.motor_mode = cfg.motor_mode;
    s_cfg.gauge_mode = cfg.gauge_mode;
    s_cfg.home_mode = cfg.home_mode;
    s_cfg.motor_curve = cfg.motor_curve;
    s_cfg.motor_max_ahead_pct = cfg.motor_max_ahead_pct;
    s_cfg.motor_max_astern_pct = cfg.motor_max_astern_pct;
    s_cfg.motor_idle_s = cfg.motor_idle_s;
    portEXIT_CRITICAL(&s_mux);
    xSemaphoreGive(lock);
    bool from_knob = s_write_from_knob;
    ESP_LOGI(TAG, "setting knob.%s changed (%s)", key, from_knob ? "knob" : "web page or API");

    if (!strcmp(key, "allow_control")) {
        knob_actions_set_allow_control(now.allow_control, from_knob ? "knob" : "web page or API");
        if (now.allow_control && !was_allowed && !from_knob) {
            uint16_t n = (uint16_t)(s_control_on_seq + 1);
            s_control_on_seq = n ? n : 1; /* 0 means never */
        }
    } else if (!strcmp(key, "anchor_radius")) {
        knob_actions_set_anchor_radius(now.anchor_radius_m);
    } else if (!strcmp(key, "demo") || !strcmp(key, "signalk")) {
        bool sk = key[0] == 's';
        if (sk ? (!s_demo && now.signalk == s_no_sk) : now.demo != s_demo) {   /* demo ignores knob.signalk */
            ESP_LOGW(TAG, "%s %s: restarting", key, (sk ? now.signalk : now.demo) ? "on" : "off");
            static esp_timer_handle_t t;
            const esp_timer_create_args_t a = { .callback = restart_cb, .name = "demo_rst" };
            if (!t && esp_timer_create(&a, &t) != ESP_OK) t = NULL;
            if (t) esp_timer_start_once(t, 800 * 1000); /* let the reply and the log line out first */
        }
    } else if (!strcmp(key, "demo_auto")) {
        if (s_demo) {
            s_ad_cmd = now.demo_auto ? 'S' : 'X';   /* started or stopped live, no restart */
            input_hook_enable(true);
        }
    } else if (!strncmp(key, "light", 5)) {
        ESP_LOGW(TAG, "light channel settings apply after a restart");
    } else if (!strcmp(key, "motor_id") || !strcmp(key, "motor_power")) {
        ESP_LOGW(TAG, "motor paths apply after a restart");
    } else if (!strncmp(key, "ha_", 3)) {
        ESP_LOGW(TAG, "Home Assistant settings apply after a restart");
    } else if (!strcmp(key, "home_mode")) {
        home_start();   /* switched on: the link starts now if it is set up */
    } else {
        apply_device_settings(&now);
    }
}

void knob_model_subscribe(void)
{
    /* The settings store is up once espos_start() has returned. The tasks already run on the defaults. */
    static knob_cfg_t cfg;
    knob_config_load(&cfg);
    knob_config_load_home(&s_hcfg);
    s_home_locked = !knob_config_ha_token_allowed(&s_hcfg);
    portENTER_CRITICAL(&s_mux);
    s_cfg = cfg;
    if (cfg.demo) {
        s_home_n = KNOB_HOME_DEMO_COUNT;
        for (int i = 0; i < s_home_n; i++) knob_home_demo(&s_home[i], i);
        snprintf(s_home_unit, sizeof(s_home_unit), "\xC2\xB0" "C");
    } else {
        s_home_n = s_hcfg.n;
        for (int i = 0; i < s_home_n; i++) knob_home_ent_init(&s_home[i], s_hcfg.ids[i]);
    }
    portEXIT_CRITICAL(&s_mux);
    knob_actions_set_anchor_radius(s_cfg.anchor_radius_m);
    knob_actions_set_allow_control(cfg.allow_control, "boot");
    apply_device_settings(&cfg);
    knob_config_watch(on_config_key);
    espos_event_subscribe(ESPOS_EVENT_UPDATE_STARTED, on_update_event, NULL);
    espos_event_subscribe(ESPOS_EVENT_UPDATE_FINISHED, on_update_event, NULL);
    s_cfg_loaded = true;
    bool held = s_ad_toggle_held;
    s_ad_toggle_held = false;
    if (cfg.demo) {
        /* Demo mode: stop the SignalK client before Wi-Fi is even up, so not a byte goes to a server. Wi-Fi and the settings
         * page stay, to switch demo off from a phone. */
        espos_sk_stop();
        knob_actions_set_demo(true);
        portENTER_CRITICAL(&s_mux);
        knob_demo_init(&s_dm, ms_now(), cfg.anchor_radius_m);
        portEXIT_CRITICAL(&s_mux);
        s_demo = true;
        ESP_LOGW(TAG, "DEMO MODE: simulated data, the SignalK client is stopped, nothing is sent");
        if (cfg.demo_auto) {
            s_ad_cmd = 'S';
            input_hook_enable(true);
            ESP_LOGW(TAG, "automatic demo: starting");
        } else if (held) {
            knob_model_autodemo_toggle();   /* a serial p during the boot: the manual demo starts the tour */
        }
        return;
    }
    if (held) knob_model_autodemo_toggle();   /* a serial p during the boot: demo mode on, restart */
    if (!cfg.signalk) {
        /* SignalK off: like demo mode, the client stops before Wi-Fi is up and nothing is subscribed. HOME and USB work. */
        espos_sk_stop();
        s_no_sk = true;
        ESP_LOGW(TAG, "SignalK is off (knob.signalk): no server, only HOME, USB and the settings");
        home_start();
        return;
    }
    subscribe_all();
    ESP_LOGI(TAG, "subscribed, %d light channel(s), autopilot '%s'", N_LIGHTS, s_cfg.autopilot_id);
    home_start();
}
