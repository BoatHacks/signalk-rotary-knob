/* SPDX-License-Identifier: Apache-2.0 */
#include "knob_config.h"

#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "espos_config.h"
#include "knob_home.h"
#include "knob_logic.h"
#include "nvs.h"

static const char *TAG = "knob_config";
#define NS "knob"

void knob_config_load_home(knob_cfg_home_t *c)
{
    memset(c, 0, sizeof(*c));
    espos_config_get_str(NS, "ha_url", c->url, sizeof(c->url), NULL);
    espos_config_get_str(NS, "ha_token", c->token, sizeof(c->token), NULL);
    {
        /* off the caller's stack, in PSRAM (several tasks load the settings) */
        char *list = heap_caps_calloc(1, 512 + 256, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        char *names = list ? list + 512 : NULL;
        if (list) {
            espos_config_get_str(NS, "ha_entities", list, 512, NULL);
            espos_config_get_str(NS, "ha_names", names, 256, NULL);
            c->n = knob_home_split_ids(list, c->ids, KNOB_CFG_MAX_HOME);
        }
        /* the names in the same order; an empty one between commas keeps Home Assistant's */
        const char *p = names ? names : "";
        for (int i = 0; i < KNOB_CFG_MAX_HOME && *p; i++) {
            const char *e = strchr(p, ',');
            size_t l = e ? (size_t)(e - p) : strlen(p);
            while (l && *p == ' ') { p++; l--; }
            while (l && p[l - 1] == ' ') l--;
            snprintf(c->names[i], sizeof(c->names[i]), "%.*s", (int)(l < 15 ? l : 15), p);
            if (!e) break;
            p = e + 1;
        }
        heap_caps_free(list);
    }
}

bool knob_config_ha_token_allowed(const knob_cfg_home_t *c)
{
    char host[96], origin[128] = "";
    bool tls;
    uint16_t port;
    if (c->token[0]) {
        if (!knob_home_parse_url(c->url, &tls, host, sizeof(host), &port)) return true; /* nothing can be sent */
        snprintf(origin, sizeof(origin), "%s://%s:%u", tls ? "https" : "http", host, (unsigned)port);
    }
    nvs_handle_t h;
    esp_err_t e = nvs_open("knob_ha", NVS_READWRITE, &h);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "Home Assistant token binding not checked: %s", esp_err_to_name(e));
        return true;
    }
    bool ok = true;
    if (!c->token[0]) {
        if (nvs_erase_all(h) == ESP_OK) nvs_commit(h);
    } else {
        char bound[sizeof(origin)] = "";
        size_t len = sizeof(bound);
        uint64_t bound_hash = 0, hash = knob_hash(c->token);
        if (nvs_get_str(h, "origin", bound, &len) != ESP_OK || nvs_get_u64(h, "token", &bound_hash) != ESP_OK) bound[0] = '\0';
        ok = knob_ha_token_may_go(bound, bound_hash, origin, hash);
        if (ok && (hash != bound_hash || strcmp(bound, origin) != 0)) {
            if (nvs_set_str(h, "origin", origin) == ESP_OK && nvs_set_u64(h, "token", hash) == ESP_OK) nvs_commit(h);
        }
    }
    nvs_close(h);
    return ok;
}

void knob_config_load(knob_cfg_t *c)
{
    memset(c, 0, sizeof(*c));
    strcpy(c->autopilot_id, "raymarineST");
    c->heading_true = true;
    c->anchor_radius_m = 35;
    c->dim_after_ms = 30000;
    c->dim_level_pct = 10;
    c->off_after_ms = 600000;
    c->brightness_pct = 100;
    c->leds_on = true;
    c->music_mode = true;
    c->ap_mode = c->lights_mode = c->anchor_mode = c->usb_mode = true;
    strcpy(c->motor_id, "main");
    c->motor_curve = 1;
    c->motor_max_ahead_pct = 50;
    c->motor_max_astern_pct = 50;
    c->motor_idle_s = 60;

    bool allow = false;
    if (espos_config_get_bool(NS, "allow_control", &allow) == ESP_OK) c->allow_control = allow;
    bool demo = false;
    if (espos_config_get_bool(NS, "demo", &demo) == ESP_OK) c->demo = demo;
    bool demo_auto = false;
    if (espos_config_get_bool(NS, "demo_auto", &demo_auto) == ESP_OK) c->demo_auto = demo_auto;
    bool demo_quiet = false;
    if (espos_config_get_bool(NS, "demo_quiet", &demo_quiet) == ESP_OK) c->demo_quiet = demo_quiet;
    espos_config_get_str(NS, "autopilot_id", c->autopilot_id, sizeof(c->autopilot_id), NULL);
    char hs[12] = "true";
    espos_config_get_str(NS, "heading_source", hs, sizeof(hs), NULL);
    c->heading_true = strcmp(hs, "magnetic") != 0;
    int32_t r = 35;
    if (espos_config_get_i32(NS, "anchor_radius", &r) == ESP_OK && r >= 5 && r <= 500) c->anchor_radius_m = (uint16_t)r;

    int32_t v = 0;
    if (espos_config_get_i32(NS, "dim_after_s", &v) == ESP_OK && v >= 0 && v <= 3600) {
        c->dim_after_ms = (uint32_t)(v == 0 ? 0 : v < 5 ? 5 : v) * 1000u;   /* 0 = never, 1..4 s count as 5 */
    }
    if (espos_config_get_i32(NS, "dim_level_pct", &v) == ESP_OK && v >= 1 && v <= 100) c->dim_level_pct = (uint8_t)v;
    if (espos_config_get_i32(NS, "off_after_min", &v) == ESP_OK && v >= 0 && v <= 240) c->off_after_ms = (uint32_t)v * 60000u;
    if (espos_config_get_i32(NS, "brightness_pct", &v) == ESP_OK && v >= 10 && v <= 100) c->brightness_pct = (uint8_t)v;
    char nm[8] = "server";
    espos_config_get_str(NS, "night_mode", nm, sizeof(nm), NULL);
    c->night_mode = !strcmp(nm, "day") ? 1 : !strcmp(nm, "night") ? 2 : 0;
    bool leds = true;
    if (espos_config_get_bool(NS, "leds_on", &leds) == ESP_OK) c->leds_on = leds;
    bool vm = true;
    if (espos_config_get_bool(NS, "music_mode", &vm) == ESP_OK) c->music_mode = vm;
    bool on;
    if (espos_config_get_bool(NS, "ap_mode", &on) == ESP_OK) c->ap_mode = on;
    if (espos_config_get_bool(NS, "lights_mode", &on) == ESP_OK) c->lights_mode = on;
    if (espos_config_get_bool(NS, "anchor_mode", &on) == ESP_OK) c->anchor_mode = on;
    if (espos_config_get_bool(NS, "usb_mode", &on) == ESP_OK) c->usb_mode = on;
    bool mm = false;
    if (espos_config_get_bool(NS, "motor_mode", &mm) == ESP_OK) c->motor_mode = mm;
    espos_config_get_str(NS, "motor_id", c->motor_id, sizeof(c->motor_id), NULL);
    if (!c->motor_id[0]) strcpy(c->motor_id, "main");
    espos_config_get_str(NS, "motor_power", c->motor_power_path, sizeof(c->motor_power_path), NULL);
    char mc[8] = "normal";
    espos_config_get_str(NS, "motor_curve", mc, sizeof(mc), NULL);
    c->motor_curve = !strcmp(mc, "gentle") ? 0 : !strcmp(mc, "quick") ? 2 : 1;
    if (espos_config_get_i32(NS, "motor_ahead", &v) == ESP_OK && v >= 10 && v <= 100) c->motor_max_ahead_pct = (uint8_t)v;
    if (espos_config_get_i32(NS, "motor_astern", &v) == ESP_OK && v >= 10 && v <= 100) c->motor_max_astern_pct = (uint8_t)v;
    if (espos_config_get_i32(NS, "motor_idle_s", &v) == ESP_OK && v >= 0 && v <= 300) c->motor_idle_s = (uint16_t)(v && v < 10 ? 10 : v);
    c->gauge_mode = true;
    if (espos_config_get_bool(NS, "gauge_mode", &on) == ESP_OK) c->gauge_mode = on;
    static const char *const gauge_default[KNOB_CFG_MAX_GAUGES] = { "environment.depth.belowTransducer", "navigation.speedOverGround",
                                                                    "environment.wind.speedApparent", "electrical.batteries.house.voltage" };
    for (int i = 1; i <= KNOB_CFG_MAX_GAUGES; i++) {
        char key[20], path[128];
        snprintf(path, sizeof(path), "%s", gauge_default[i - 1]);
        snprintf(key, sizeof(key), "gauge%d_path", i);
        espos_config_get_str(NS, key, path, sizeof(path), NULL);   /* a stored empty path switches the page off */
        if (!path[0]) continue;
        snprintf(c->gauges[c->n_gauges].path, sizeof(c->gauges[0].path), "%s", path);
        snprintf(key, sizeof(key), "gauge%d_name", i);
        espos_config_get_str(NS, key, c->gauges[c->n_gauges].name, sizeof(c->gauges[0].name), NULL);
        c->n_gauges++;
    }
    if (espos_config_get_bool(NS, "home_mode", &on) == ESP_OK) c->home_mode = on;
    c->signalk = true;
    if (espos_config_get_bool(NS, "signalk", &on) == ESP_OK) c->signalk = on;
    char hp[16] = "chartplotter";
    espos_config_get_str(NS, "hid_profile", hp, sizeof(hp), NULL);
    c->hid_profile = !strcmp(hp, "media") ? 1 : !strcmp(hp, "nav") ? 2 : 0;

    for (int i = 1; i <= KNOB_CFG_MAX_LIGHTS; i++) {
        char key[20], path[128] = "", name[16] = "", form[8] = "onoff";
        snprintf(key, sizeof(key), "light%d_path", i);
        espos_config_get_str(NS, key, path, sizeof(path), NULL);
        if (!path[0]) continue;
        snprintf(key, sizeof(key), "light%d_name", i);
        espos_config_get_str(NS, key, name, sizeof(name), NULL);
        snprintf(key, sizeof(key), "light%d_form", i);
        espos_config_get_str(NS, key, form, sizeof(form), NULL);
        knob_cfg_light_t *l = &c->lights[c->n_lights++];
        strncpy(l->path, path, sizeof(l->path) - 1);
        if (name[0]) strncpy(l->name, name, sizeof(l->name) - 1);
        else snprintf(l->name, sizeof(l->name), "LIGHT %d", i);
        for (char *p = l->name; *p; p++) if (*p >= 'a' && *p <= 'z') *p = (char)(*p - 32);
        l->onoff = strcmp(form, "level") != 0;
    }
    ESP_LOGI(TAG, "autopilot '%s', heading %s, anchor radius %u m, %d light channel(s), allow control %s", c->autopilot_id,
             c->heading_true ? "true" : "magnetic", (unsigned)c->anchor_radius_m, c->n_lights, c->allow_control ? "on" : "off");
}

static bool set_done(const char *key, esp_err_t e)
{
    if (e != ESP_OK) ESP_LOGW(TAG, "knob.%s not stored: %s", key, esp_err_to_name(e));
    return e == ESP_OK;
}

bool knob_config_set_int(const char *key, int32_t v) { return set_done(key, espos_config_set_i32(NS, key, v)); }
bool knob_config_set_bool(const char *key, bool v) { return set_done(key, espos_config_set_bool(NS, key, v)); }
bool knob_config_set_str(const char *key, const char *v) { return set_done(key, espos_config_set_str(NS, key, v)); }

void knob_config_clear_wifi(void)
{
    for (int i = 0; i < 4; i++) {
        char k[8];
        snprintf(k, sizeof(k), "ssid%d", i);
        espos_config_set_str("wifi", k, "");
        snprintf(k, sizeof(k), "psk%d", i);
        espos_config_set_str("wifi", k, "");
    }
    ESP_LOGW(TAG, "Wi-Fi networks cleared");
}

static void (*s_watch_cb)(const char *key);

static void on_change(const char *ns, const char *key, void *arg)
{
    (void)arg;
    if (s_watch_cb && ns && key && !strcmp(ns, NS)) s_watch_cb(key);
}

void knob_config_watch(void (*cb)(const char *key))
{
    s_watch_cb = cb;
    if (espos_config_subscribe(on_change, NULL) != ESP_OK) ESP_LOGW(TAG, "no config subscription slot: changes need a restart");
}

#define STATE_NS "knob_state"
static bool s_state_read;
static int s_last_mode = -1;
static bool s_last_hid;

static void state_read(void)
{
    if (s_state_read) return;
    s_state_read = true;
    nvs_handle_t h;
    if (nvs_open(STATE_NS, NVS_READONLY, &h) != ESP_OK) return;
    int8_t v;
    uint8_t b;
    if (nvs_get_i8(h, "mode", &v) == ESP_OK) s_last_mode = v;
    if (nvs_get_u8(h, "hid", &b) == ESP_OK) s_last_hid = b != 0;
    nvs_close(h);
}

int knob_config_last_mode(void)
{
    state_read();
    return s_last_mode;
}

bool knob_config_last_hid(void)
{
    state_read();
    return s_last_hid;
}

void knob_config_save_last_mode(int mode, bool hid)
{
    state_read();
    if (hid) mode = s_last_mode;
    if (mode == s_last_mode && hid == s_last_hid) return;
    nvs_handle_t h;
    esp_err_t e = nvs_open(STATE_NS, NVS_READWRITE, &h);
    if (e == ESP_OK) {
        e = nvs_set_i8(h, "mode", (int8_t)mode);
        if (e == ESP_OK) e = nvs_set_u8(h, "hid", hid ? 1 : 0);
        if (e == ESP_OK) e = nvs_commit(h);
        nvs_close(h);
    }
    if (e == ESP_OK) {
        s_last_mode = mode;
        s_last_hid = hid;
    } else {
        ESP_LOGW(TAG, "last mode not stored: %s", esp_err_to_name(e));
    }
}
