/* SPDX-License-Identifier: Apache-2.0
 * Home Assistant mode (#19): one Home Assistant entity per page, turn to adjust, press to act. The rules as pure code: the
 * entity's state from Home Assistant's compact subscribe_entities messages (read with a scanner that allocates nothing), what
 * a turn and a press do per domain (the service call), what the screen shows, and a simulated set for demo mode.
 * docs/plans/issue-19-home-assistant.md has the decisions. No ESP-IDF, host tested. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KNOB_HOME_MAX 8           /* pages */
#define KNOB_HOME_ID_MAX 64       /* an entity id with its NUL */

/* The kinds of page, from the entity id's domain. */
typedef enum {
    KNOB_HOME_UNKNOWN = 0,
    KNOB_HOME_LIGHT,      /* light */
    KNOB_HOME_SWITCH,     /* switch, input_boolean, automation */
    KNOB_HOME_FAN,        /* fan */
    KNOB_HOME_COVER,      /* cover */
    KNOB_HOME_CLIMATE,    /* climate */
    KNOB_HOME_MEDIA,      /* media_player */
    KNOB_HOME_NUMBER,     /* input_number, number */
    KNOB_HOME_SCENE,      /* scene, script, button, input_button */
    KNOB_HOME_LOCK,       /* lock */
    KNOB_HOME_SENSOR,     /* sensor, binary_sensor */
} knob_home_kind_t;

/* The kind of an entity id ("light.saloon"), UNKNOWN for a domain the knob does not handle or a malformed id. */
knob_home_kind_t knob_home_kind(const char *entity_id);

/* Whether an entity id looks valid: a known domain, a dot, a lower case object id of a-z, 0-9 and _. */
bool knob_home_id_ok(const char *entity_id);

/* Splits a comma separated list of entity ids (spaces around them are ignored) into ids[max]. Returns the count of valid
 * ids, in their order. Invalid ones are skipped. */
int knob_home_split_ids(const char *list, char ids[][KNOB_HOME_ID_MAX], int max);

/* Home Assistant's base URL ("http://homeassistant.local:8123", also https, ws and wss, a path or a trailing slash is
 * ignored) to the host, the port (default 80, or 443 for https and wss) and whether it is TLS. false when it is not such a
 * URL. */
bool knob_home_parse_url(const char *url, bool *tls, char *host, size_t host_n, uint16_t *port);

/* What the knob knows of one entity. Values in Home Assistant's own units (brightness 0..255, volume 0..1). */
typedef struct {
    char id[KNOB_HOME_ID_MAX];
    uint8_t kind;                 /* knob_home_kind_t */
    bool known;                   /* a state arrived since the subscription */
    char state[24];               /* "on", "off", "unavailable", "21.5", "playing" ... */
    char name[24];                /* friendly_name, transliterated to ASCII, "" unknown */
    char unit[12];                /* unit_of_measurement */
    bool has_level;
    double level;                 /* light brightness, fan percentage, cover current_position, media volume_level,
                                   * climate target temperature. Numbers keep theirs in the state. */
    bool has_min, has_max, has_step;
    double min, max, step;        /* number min/max/step, climate min_temp/max_temp/target_temp_step, fan percentage_step */
    bool has_current;
    double current;               /* climate current_temperature */
    bool has_rgb;
    uint32_t rgb;                 /* light rgb_color, 0xRRGGBB */
    bool dimmable;                /* light: a color mode other than onoff, or a brightness seen */
    uint32_t features;            /* supported_features */
    bool muted;                   /* media is_volume_muted */
    char title[32];               /* media_title */
    char artist[24];              /* media_artist */
    char action[16];              /* climate hvac_action */
} knob_home_ent_t;

/* Clears an entity and sets its id and kind. */
void knob_home_ent_init(knob_home_ent_t *e, const char *entity_id);

/* Applies one message of a subscribe_entities subscription to the entities: the whole message ({"id":..,"type":"event",
 * "event":{...}}) or only its event object. "a" adds entities with their state and attributes, "c" changes them ("+" new
 * values, "-" removed attributes), "r" removes them (they become unknown). Entities not in ents are ignored. Returns how many
 * entities changed, -1 when the text is not such a message. */
int knob_home_apply(knob_home_ent_t *ents, int n, const char *json, size_t len);

/* The temperature unit from a get_config result ({"id":..,"type":"result","success":true,"result":{"unit_system":
 * {"temperature":"°C"}}}). Returns true and copies it when found. */
bool knob_home_config_temp_unit(const char *json, size_t len, char *out, size_t n);

/* A message's "type" and "id" (0 when it has none). Returns false when the text has no type. */
bool knob_home_msg_type(const char *json, size_t len, char *type, size_t n, int *id);

/* Whether a result message reports success. */
bool knob_home_msg_success(const char *json, size_t len);

/* Whether the entity is unavailable (state "unavailable" or "unknown" for a kind that needs a state). */
bool knob_home_unavailable(const knob_home_ent_t *e);

/* Whether a turn adjusts a value on this page (else it changes the page). */
bool knob_home_adjustable(const knob_home_ent_t *e);

/* The adjustable value in display units: light brightness and fan, cover and media volume in percent (0..100), climate the
 * target temperature, a number its value. A light or fan that is off is 0. Returns false when there is none. */
bool knob_home_value(const knob_home_ent_t *e, double *v);

/* The range and step of the value in display units. */
void knob_home_range(const knob_home_ent_t *e, double *lo, double *hi, double *step);

/* The value after `clicks` encoder clicks from `from`, by the step, clamped to the range. */
double knob_home_adjust(const knob_home_ent_t *e, double from, int clicks);

/* A service call: domain and service, and the service_data object (with its braces). The entity goes in the target. */
typedef struct {
    char domain[16];
    char service[24];
    char data[64];
} knob_home_call_t;

/* The call that sets the value v (display units). Returns false when the page has no value. */
bool knob_home_call_set(const knob_home_ent_t *e, double v, knob_home_call_t *out);

/* The call a press makes. Returns false when a press does nothing on this page. */
bool knob_home_call_press(const knob_home_ent_t *e, knob_home_call_t *out);

/* Whether a press needs a confirm turn first (a lock). */
bool knob_home_press_confirms(const knob_home_ent_t *e);

/* The whole call_service message for a call on an entity, with the message id. Returns the length, 0 when it did not fit. */
size_t knob_home_call_json(const knob_home_call_t *c, const char *entity_id, int id, char *out, size_t n);

/* The subscribe_entities message for the entities, with the message id. Returns the length, 0 when it did not fit. */
size_t knob_home_subscribe_json(char ids[][KNOB_HOME_ID_MAX], int count, int id, char *out, size_t n);

/* What the screen shows for a page. */
typedef struct {
    char name[24];         /* upper case: the configured name, friendly_name, or made from the id */
    char value[16];        /* large: "45%", "ON", "21.5°", "LOCKED", "12.3", "---" */
    char unit[12];         /* small under it: a sensor's or number's unit, the temperature unit */
    char line[32];         /* the line under: "NOW 19.8°", the media title, "OPENING", "PRESS TO RUN" */
    uint8_t kind;          /* knob_home_kind_t */
    bool known;            /* a state arrived */
    bool available;        /* false: UNAVAILABLE */
    bool on;               /* drawn lit: on, open, playing, unlocked, heating */
    bool adjustable;       /* a turn adjusts (knob_home_adjustable) */
    bool has_value;        /* value, lo, hi and step below are valid */
    double v, lo, hi, step;
    uint8_t decimals;      /* for v: 0 percent and whole numbers, 1 for half steps */
    char suffix[4];        /* after v: "%", "°", "" */
    uint32_t color;        /* accent: a light's colour, 0 = the palette's */
    bool confirms;         /* a press asks for a confirm turn (lock) */
    char confirm[24];      /* the confirm prompt's action: "UNLOCK", "LOCK" */
    bool press_acts;       /* a press does something */
} knob_home_view_t;

/* The view of an entity. name overrides the shown name when not empty. temp_unit is Home Assistant's ("°C"), "" unknown. */
void knob_home_view(const knob_home_ent_t *e, const char *name, const char *temp_unit, knob_home_view_t *v);

/* Formats a value of the view in its decimals with its suffix ("45%", "21.5°"). */
void knob_home_format(const knob_home_view_t *v, double value, char *out, size_t n);

/* Demo mode: the simulated entities for page i (of KNOB_HOME_DEMO_COUNT): saloon light, cabin fan, the hatch cover, the
 * heater, the stereo, the water tank level (a number), the evening scene, the companionway lock. */
#define KNOB_HOME_DEMO_COUNT 8
void knob_home_demo(knob_home_ent_t *e, int i);
/* Demo mode: what a call would do on the simulated entity (no Home Assistant). */
void knob_home_demo_call(knob_home_ent_t *e, const knob_home_call_t *c);

#ifdef __cplusplus
}
#endif
