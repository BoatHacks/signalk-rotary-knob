/* SPDX-License-Identifier: Apache-2.0
 * Home Assistant link (#19). See knob_ha.h.
 *
 * One task owns the connection: it connects (TCP or TLS with the certificate bundle), answers auth_required with the token,
 * asks for the configuration (the temperature unit) and subscribes to the entities, then reads messages and sends the queued
 * service calls between reads. A ping every 20 s; nothing heard for 50 s and the link is dropped and made again. Waits grow
 * from 2 s to 60 s between tries, 5 minutes after Home Assistant refused the token. The stack and the receive buffer are in
 * PSRAM: internal RAM is the scarce resource on this board. */
#include "knob_ha.h"

#include <stdio.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_transport.h"
#include "esp_transport_ssl.h"
#include "esp_transport_tcp.h"
#include "esp_transport_ws.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "knob_ha";

#define ID_CONFIG 1
#define ID_SUBSCRIBE 2
#define ID_FIRST_CALL 10
#define RX_MAX (64 * 1024)          /* a bigger message is read and dropped */
#define RX_START 4096
#define PING_MS 20000
#define SILENT_MS 50000             /* nothing heard for this long: the link is dead */
#define MSG_MS 5000                 /* one message must arrive whole within this */
#define CONNECT_MS 10000
#define CALL_SLOTS 8                /* calls waiting for their result */

typedef struct {
    int page;
    knob_home_call_t call;
    char entity[KNOB_HOME_ID_MAX];
} req_t;

static struct {
    char host[96];
    uint16_t port;
    bool tls;
    char token[260];
    char ids[KNOB_HOME_MAX][KNOB_HOME_ID_MAX];
    int n;
    knob_ha_cb_t cb;
    QueueHandle_t q;
    portMUX_TYPE mux;
    knob_ha_status_t st;
    int next_id;
    struct { int id, page; } pending[CALL_SLOTS];
} s = { .mux = portMUX_INITIALIZER_UNLOCKED };

static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

static void set_state(knob_ha_state_t st, const char *err)
{
    portENTER_CRITICAL(&s.mux);
    s.st.state = st;
    if (err) snprintf(s.st.error, sizeof(s.st.error), "%s", err);
    portEXIT_CRITICAL(&s.mux);
}

void knob_ha_status(knob_ha_status_t *out)
{
    portENTER_CRITICAL(&s.mux);
    *out = s.st;
    portEXIT_CRITICAL(&s.mux);
}

bool knob_ha_call(int page, const knob_home_call_t *c, const char *entity_id)
{
    if (!s.q) return false;
    knob_ha_status_t st;
    knob_ha_status(&st);
    if (st.state != KNOB_HA_ONLINE) return false;
    req_t r = { .page = page, .call = *c };
    snprintf(r.entity, sizeof(r.entity), "%s", entity_id);
    return xQueueSend(s.q, &r, 0) == pdTRUE;
}

static bool send_text(esp_transport_handle_t ws, const char *msg, size_t len)
{
    int w = esp_transport_ws_send_raw(ws, WS_TRANSPORT_OPCODES_TEXT | WS_TRANSPORT_OPCODES_FIN, msg, (int)len, 3000);
    return w == (int)len;
}

/* Reads one whole text message into *buf (grown up to RX_MAX). Returns its length, 0 when nothing came within wait_ms (or a
 * control frame was handled), -1 when the link is broken or closed. A message over RX_MAX is read and dropped (returns 0). */
static int read_msg(esp_transport_handle_t ws, char **buf, size_t *cap, int wait_ms)
{
    int pr = esp_transport_poll_read(ws, wait_ms);
    if (pr < 0) return -1;
    if (pr == 0) return 0;
    size_t have = 0, frame_got = 0;
    bool dropping = false;
    uint32_t start = now_ms();
    for (;;) {
        if (now_ms() - start > MSG_MS) return -1;   /* out of step with the server */
        if (have + 1 >= *cap) {
            if (*cap >= RX_MAX) {
                if (!dropping) ESP_LOGW(TAG, "message over %d bytes dropped", RX_MAX);
                dropping = true;
                have = 0;
            } else {
                size_t ncap = *cap * 2 > RX_MAX ? RX_MAX : *cap * 2;
                char *nb = heap_caps_realloc(*buf, ncap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (!nb) return -1;
                *buf = nb;
                *cap = ncap;
            }
        }
        int r = esp_transport_read(ws, *buf + have, (int)(*cap - have - 1), (have || frame_got || dropping) ? 1000 : 200);
        if (r < 0) return -1;
        ws_transport_opcodes_t op = esp_transport_ws_get_read_opcode(ws);
        if (op == WS_TRANSPORT_OPCODES_CLOSE) return -1;
        int total = esp_transport_ws_get_read_payload_len(ws);
        bool fin = esp_transport_ws_get_fin_flag(ws);
        if (r == 0) {
            bool data = op == WS_TRANSPORT_OPCODES_TEXT || op == WS_TRANSPORT_OPCODES_CONT || op == WS_TRANSPORT_OPCODES_BINARY;
            if (data && total == 0 && fin) break;            /* an empty final frame ends the message */
            if (!have && !frame_got && !dropping) return 0;  /* a ping or pong, or nothing */
            continue;                                        /* the rest is on its way */
        }
        have += (size_t)r;
        frame_got += (size_t)r;
        if (total <= 0 || frame_got >= (size_t)total) {
            frame_got = 0;
            if (fin) break;
        }
    }
    if (dropping) return 0;
    (*buf)[have] = '\0';
    return (int)have;
}

static void remember_call(int id, int page)
{
    for (int i = 0; i < CALL_SLOTS; i++) {
        if (s.pending[i].id == 0) { s.pending[i].id = id; s.pending[i].page = page; return; }
    }
    /* full: forget the oldest */
    memmove(&s.pending[0], &s.pending[1], sizeof(s.pending[0]) * (CALL_SLOTS - 1));
    s.pending[CALL_SLOTS - 1].id = id;
    s.pending[CALL_SLOTS - 1].page = page;
}

static int take_call(int id)
{
    for (int i = 0; i < CALL_SLOTS; i++) {
        if (s.pending[i].id == id) { s.pending[i].id = 0; return s.pending[i].page; }
    }
    return -1;
}

static void link_task(void *arg)
{
    (void)arg;
    size_t cap = RX_START;
    char *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *out = heap_caps_malloc(1024, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf || !out) {
        set_state(KNOB_HA_OFF, "out of memory");
        vTaskDelete(NULL);
        return;
    }
    uint32_t backoff = 2000;
    for (;;) {
        set_state(KNOB_HA_CONNECTING, NULL);
        esp_transport_handle_t tcp = s.tls ? esp_transport_ssl_init() : esp_transport_tcp_init();
        if (tcp && s.tls) esp_transport_ssl_crt_bundle_attach(tcp, esp_crt_bundle_attach);
        esp_transport_handle_t ws = tcp ? esp_transport_ws_init(tcp) : NULL;
        bool online = false, refused = false;
        if (!ws) {
            set_state(KNOB_HA_CONNECTING, "out of memory for the connection");
        } else {
            esp_transport_ws_set_path(ws, "/api/websocket");
            ESP_LOGI(TAG, "connecting to %s://%s:%u/api/websocket", s.tls ? "wss" : "ws", s.host, s.port);
            if (esp_transport_connect(ws, s.host, s.port, CONNECT_MS) < 0) {
                int http = esp_transport_ws_get_upgrade_request_status(ws);
                char e[48];
                if (http > 0) snprintf(e, sizeof(e), "HTTP %d from Home Assistant", http);
                else snprintf(e, sizeof(e), "cannot reach %.30s", s.host);
                ESP_LOGW(TAG, "%s", e);
                set_state(KNOB_HA_CONNECTING, e);
            } else {
                uint32_t heard = now_ms(), pinged = now_ms();
                bool subscribed = false;
                for (;;) {
                    int len = read_msg(ws, &buf, &cap, 100);
                    if (len < 0) {
                        ESP_LOGW(TAG, "link lost");
                        set_state(KNOB_HA_CONNECTING, "link lost");
                        break;
                    }
                    uint32_t t = now_ms();
                    if (len > 0) {
                        heard = t;
                        char type[24];
                        int id = 0;
                        if (!knob_home_msg_type(buf, (size_t)len, type, sizeof(type), &id)) continue;
                        if (!strcmp(type, "auth_required")) {
                            /* the version, then the token */
                            const char *v = strstr(buf, "\"ha_version\":\"");
                            if (v) {
                                v += 14;
                                size_t l = strcspn(v, "\"");
                                portENTER_CRITICAL(&s.mux);
                                snprintf(s.st.version, sizeof(s.st.version), "%.*s", (int)(l < 15 ? l : 15), v);
                                portEXIT_CRITICAL(&s.mux);
                            }
                            int l = snprintf(out, 1024, "{\"type\":\"auth\",\"access_token\":\"%s\"}", s.token);
                            if (l <= 0 || l >= 1024 || !send_text(ws, out, (size_t)l)) break;
                        } else if (!strcmp(type, "auth_invalid")) {
                            ESP_LOGW(TAG, "Home Assistant refused the token");
                            set_state(KNOB_HA_AUTH_FAILED, "Home Assistant refused the token");
                            refused = true;
                            break;
                        } else if (!strcmp(type, "auth_ok")) {
                            int l = snprintf(out, 1024, "{\"id\":%d,\"type\":\"get_config\"}", ID_CONFIG);
                            if (!send_text(ws, out, (size_t)l)) break;
                            size_t sl = knob_home_subscribe_json(s.ids, s.n, ID_SUBSCRIBE, out, 1024);
                            if (!sl || !send_text(ws, out, sl)) break;
                            s.next_id = ID_FIRST_CALL;
                            memset(s.pending, 0, sizeof(s.pending));
                            xQueueReset(s.q);   /* calls from before this link would act late */
                        } else if (!strcmp(type, "event") && id == ID_SUBSCRIBE) {
                            if (s.cb.on_event) s.cb.on_event(buf, (size_t)len);
                        } else if (!strcmp(type, "result")) {
                            bool ok = knob_home_msg_success(buf, (size_t)len);
                            if (id == ID_CONFIG) {
                                char u[12];
                                if (ok && knob_home_config_temp_unit(buf, (size_t)len, u, sizeof(u)) && s.cb.on_temp_unit) s.cb.on_temp_unit(u);
                            } else if (id == ID_SUBSCRIBE) {
                                if (!ok) {
                                    ESP_LOGW(TAG, "subscribe refused: %.120s", buf);
                                    set_state(KNOB_HA_CONNECTING, "subscription refused");
                                    break;
                                }
                                subscribed = true;
                                online = true;
                                backoff = 2000;
                                set_state(KNOB_HA_ONLINE, "");
                                ESP_LOGI(TAG, "online, %d entit%s", s.n, s.n == 1 ? "y" : "ies");
                                if (s.cb.on_link) s.cb.on_link(true);
                            } else {
                                int page = take_call(id);
                                if (!ok) ESP_LOGW(TAG, "call %d refused: %.160s", id, buf);
                                if (page >= 0 && s.cb.on_result) s.cb.on_result(page, ok);
                            }
                        }
                    }
                    if (subscribed) {
                        req_t r;
                        while (xQueueReceive(s.q, &r, 0) == pdTRUE) {
                            int id = s.next_id++;
                            size_t l = knob_home_call_json(&r.call, r.entity, id, out, 1024);
                            if (!l) continue;
                            ESP_LOGI(TAG, "call %d %s.%s %s %s", id, r.call.domain, r.call.service, r.entity, r.call.data);
                            if (!send_text(ws, out, l)) { len = -1; break; }
                            remember_call(id, r.page);
                        }
                        if (len < 0) {
                            set_state(KNOB_HA_CONNECTING, "link lost");
                            break;
                        }
                    }
                    if (t - pinged >= PING_MS) {
                        pinged = t;
                        int l = snprintf(out, 1024, "{\"id\":%d,\"type\":\"ping\"}", s.next_id++);
                        if (!send_text(ws, out, (size_t)l)) {
                            set_state(KNOB_HA_CONNECTING, "link lost");
                            break;
                        }
                    }
                    if (t - heard >= SILENT_MS) {
                        ESP_LOGW(TAG, "nothing heard for %d s", SILENT_MS / 1000);
                        set_state(KNOB_HA_CONNECTING, "no answer");
                        break;
                    }
                }
                esp_transport_close(ws);
            }
        }
        if (ws) esp_transport_destroy(ws);
        if (tcp) esp_transport_destroy(tcp);
        if (online && s.cb.on_link) s.cb.on_link(false);
        /* give the receive buffer's growth back between links */
        if (cap > RX_START) {
            char *nb = heap_caps_realloc(buf, RX_START, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (nb) { buf = nb; cap = RX_START; }
        }
        uint32_t wait = refused ? 300000 : backoff;
        if (!refused && backoff < 60000) backoff *= 2;
        vTaskDelay(pdMS_TO_TICKS(wait));
    }
}

esp_err_t knob_ha_start(const char *url, const char *token, char ids[][KNOB_HOME_ID_MAX], int n, const knob_ha_cb_t *cb)
{
    if (s.q) return ESP_ERR_INVALID_STATE;
    if (!url || !token || !token[0] || n <= 0) return ESP_ERR_INVALID_ARG;
    if (!knob_home_parse_url(url, &s.tls, s.host, sizeof(s.host), &s.port)) {
        set_state(KNOB_HA_OFF, "the URL is not http:// or https://");
        return ESP_ERR_INVALID_ARG;
    }
    snprintf(s.token, sizeof(s.token), "%s", token);
    s.n = n > KNOB_HOME_MAX ? KNOB_HOME_MAX : n;
    for (int i = 0; i < s.n; i++) memcpy(s.ids[i], ids[i], KNOB_HOME_ID_MAX);
    if (cb) s.cb = *cb;
    s.q = xQueueCreate(8, sizeof(req_t));
    if (!s.q) return ESP_ERR_NO_MEM;
    set_state(KNOB_HA_CONNECTING, "");
    if (xTaskCreateWithCaps(link_task, "knob_ha", 8192, NULL, 3, NULL, MALLOC_CAP_SPIRAM) != pdPASS) {
        set_state(KNOB_HA_OFF, "no task");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
