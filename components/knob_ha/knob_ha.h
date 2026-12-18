/* SPDX-License-Identifier: Apache-2.0
 * Home Assistant link (#19): the knob's own WebSocket connection to Home Assistant's /api/websocket. Authenticates with a
 * long-lived access token, subscribes to the chosen entities (subscribe_entities) and sends service calls. Reconnects by
 * itself. The entity rules are knob_home in knob_logic; this file is only the connection. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "knob_home.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    KNOB_HA_OFF = 0,        /* not set up (no URL, token or entity), or not started */
    KNOB_HA_CONNECTING,     /* connecting, or waiting before the next try */
    KNOB_HA_AUTH_FAILED,    /* Home Assistant refused the token */
    KNOB_HA_ONLINE,         /* authenticated and subscribed */
} knob_ha_state_t;

typedef struct {
    knob_ha_state_t state;
    char error[48];          /* the last problem, "" none */
    char version[16];        /* Home Assistant's version from auth_required */
} knob_ha_status_t;

typedef struct {
    /* A subscription message ({"id":..,"type":"event","event":{"a"|"c"|"r":...}}). Called on the link's task. */
    void (*on_event)(const char *json, size_t len);
    /* The temperature unit from get_config ("°C"). Called on the link's task. */
    void (*on_temp_unit)(const char *unit);
    /* The link went down or came up (online true once subscribed). Called on the link's task. */
    void (*on_link)(bool online);
    /* The result of a call made with knob_ha_call: the page it was for and whether Home Assistant accepted it. */
    void (*on_result)(int page, bool ok);
} knob_ha_cb_t;

/* Starts the link. url: "http://homeassistant.local:8123" (also https, ws, wss). The ids are copied. Does nothing and
 * returns ESP_ERR_INVALID_ARG when the URL, the token or the list is empty. */
esp_err_t knob_ha_start(const char *url, const char *token, char ids[][KNOB_HOME_ID_MAX], int n, const knob_ha_cb_t *cb);

/* Queues a service call on an entity, for page `page`. false when the link is not online or the queue is full. */
bool knob_ha_call(int page, const knob_home_call_t *c, const char *entity_id);

void knob_ha_status(knob_ha_status_t *out);

#ifdef __cplusplus
}
#endif
