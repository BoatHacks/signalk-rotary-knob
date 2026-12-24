/* SPDX-License-Identifier: Apache-2.0
 * The knob's own settings, stored in the espOS config store (NVS) under the "knob" namespace and edited on the espOS settings
 * page or through its REST config API. Descriptor: config/knob.json. The light channels apply after a restart, the other keys
 * at once (knob_config_watch). */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define KNOB_CFG_MAX_LIGHTS 6
#define KNOB_CFG_MAX_GAUGES 4
#define KNOB_CFG_MAX_HOME 8      /* KNOB_HOME_MAX */

typedef struct {
    char name[16];
    char path[128];
    bool onoff;      /* true: a relay (PUT 1 or 0), false: a dimmer (PUT a ratio 0 to 1) */
} knob_cfg_light_t;

typedef struct {
    bool allow_control;      /* autopilot and anchor commands may leave the knob (SPEC section 2), off by default */
    bool demo;               /* demo mode (#4): simulated data, the SignalK client stopped, chosen at boot */
    bool demo_auto;          /* automatic demo (#10): with demo on, the scripted tour runs by itself */
    bool demo_quiet;         /* the automatic demo without the input indicators and captions (DEMO MODE QUIET), for filming */
    char autopilot_id[32];
    bool heading_true;       /* true: navigation.headingTrue, false: navigation.headingMagnetic */
    uint16_t anchor_radius_m;
    uint32_t dim_after_ms;   /* idle time before the backlight dims */
    uint8_t dim_level_pct;
    uint32_t off_after_ms;   /* idle time before the backlight goes off, 0 = never */
    uint8_t brightness_pct;  /* backlight while in use */
    uint8_t night_mode;      /* 0 follow environment.mode, 1 day, 2 night */
    bool leds_on;            /* false: every LED dark, the alarm included */
    uint8_t hid_profile;     /* usb_hid_profile_t: 0 chartplotter, 1 media, 2 nav */
    bool ap_mode, lights_mode, anchor_mode, usb_mode; /* those modes are on the ring (MODES page), on by default */
    bool music_mode;        /* the MUSIC mode is on the ring */
    bool motor_mode;         /* the MOTOR mode is on the ring (#8), off by default */
    char motor_id[32];       /* propulsion.<id> */
    char motor_power_path[128]; /* watts, empty = none */
    uint8_t motor_curve;     /* knob_motor_curve_t: 0 gentle, 1 normal, 2 quick */
    uint8_t motor_max_ahead_pct;
    uint8_t motor_max_astern_pct;
    uint16_t motor_idle_s;   /* 0 never, else 10..300 */
    bool gauge_mode;         /* the GAUGE mode is on the ring (#16), on by default */
    int n_gauges;            /* gauge pages with a non-empty path, compacted to the front of gauges[] */
    struct {
        char path[128];
        char name[16];       /* "" = from the path's meta or the path */
    } gauges[KNOB_CFG_MAX_GAUGES];
    bool signalk;            /* the SignalK client runs (on by default); off for a HOME or USB only knob */
    bool home_mode;          /* the HOME mode is on the ring (#19), off by default. The link's settings: knob_cfg_home_t */
    int n_lights;            /* channels with a non-empty path, compacted to the front of lights[] */
    knob_cfg_light_t lights[KNOB_CFG_MAX_LIGHTS];
} knob_cfg_t;

/* Home Assistant (#19): kept apart from knob_cfg_t, which is copied onto task stacks. Read once at boot (restart required). */
typedef struct {
    char url[128];           /* Home Assistant's base URL, "" not set up */
    char token[256];         /* long-lived access token (a secret) */
    int n;                   /* valid entity ids, in page order */
    char ids[KNOB_CFG_MAX_HOME][64];
    char names[KNOB_CFG_MAX_HOME][16]; /* "" = the entity's friendly_name */
} knob_cfg_home_t;

/* Reads the Home Assistant settings. Reads the settings store: internal RAM stack only, like knob_config_load(). */
void knob_config_load_home(knob_cfg_home_t *out);

/* Binds the token to the address's scheme, host and port the first time they are seen together, and says whether this pair may
 * be used: false when the address changed and the token did not. Removing the token (and restarting) drops the binding.
 * May write flash: internal RAM stack only. */
bool knob_config_ha_token_allowed(const knob_cfg_home_t *c);

/* Reads the settings. Falls back to the descriptor defaults, so it always fills in something usable. Reads the settings store:
 * call it from a task whose stack is in internal RAM. */
void knob_config_load(knob_cfg_t *out);

/* Writes one key of the knob namespace (the settings screen). The change reaches the watcher like any other. Writes flash:
 * call it from a task whose stack is in internal RAM (the LVGL task). */
bool knob_config_set_int(const char *key, int32_t v);
bool knob_config_set_bool(const char *key, bool v);
bool knob_config_set_str(const char *key, const char *v);

/* Reset setup: forgets the Wi-Fi networks (espOS's wifi.ssid0..3 and their passwords), so the setup access point opens at the
 * next start. Writes flash: internal RAM stack only. */
void knob_config_clear_wifi(void);

/* Calls cb(key) after every committed change of a key in the "knob" namespace, from the settings page, the config API or an
 * import. It runs on the writer's task (espOS's httpd task, stack in internal RAM), so it may call knob_config_load(). One
 * watcher. Call after espos_start(). */
void knob_config_watch(void (*cb)(const char *key));

/* The last mode, kept in its own NVS namespace ("knob_state"), not on the settings page: the last non-HID mode (-1 when none
 * is stored) and whether USB-HID was on screen after it. Call after espos_start() (NVS is up then). */
int knob_config_last_mode(void);
bool knob_config_last_hid(void);
/* Stores a mode change when it differs from what is stored. hid true: USB-HID was chosen, mode is ignored and the last non-HID
 * mode stays. Writes flash, which stops the caches: call it only from a task whose stack is in internal RAM (the LVGL task),
 * never from one with a PSRAM stack (input, model, worker). */
void knob_config_save_last_mode(int mode, bool hid);
