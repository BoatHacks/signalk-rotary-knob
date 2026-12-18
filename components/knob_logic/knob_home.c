/* SPDX-License-Identifier: Apache-2.0
 * Home Assistant mode (#19), the pure rules. See knob_home.h. */
#include "knob_home.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- A JSON scanner that allocates nothing. Every function takes the end of the text; a value pointer points at the first
 * character of the value. Only what the Home Assistant messages need: objects, arrays, strings, numbers, true, false, null. */

static const char *jws(const char *p, const char *e)
{
    while (p && p < e && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    return p;
}

/* p at the opening quote: returns the character after the closing quote, NULL when the string does not end. */
static const char *jstr_end(const char *p, const char *e)
{
    if (!p || p >= e || *p != '"') return NULL;
    for (p++; p < e; p++) {
        if (*p == '\\') { p++; continue; }
        if (*p == '"') return p + 1;
    }
    return NULL;
}

/* p at a value: returns the character after it, NULL when it is broken. */
static const char *jskip(const char *p, const char *e)
{
    p = jws(p, e);
    if (!p || p >= e) return NULL;
    if (*p == '"') return jstr_end(p, e);
    if (*p == '{' || *p == '[') {
        int depth = 0;
        while (p < e) {
            if (*p == '"') {
                p = jstr_end(p, e);
                if (!p) return NULL;
                continue;
            }
            if (*p == '{' || *p == '[') depth++;
            else if (*p == '}' || *p == ']') {
                if (--depth == 0) return p + 1;
            }
            p++;
        }
        return NULL;
    }
    const char *s = p;
    while (p < e && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\n' && *p != '\r' && *p != '\t') p++;
    return p > s ? p : NULL;
}

typedef struct {
    const char *p, *e;
    bool first;
} jit_t;

/* v at '{' or '[' */
static bool jit_begin(jit_t *it, const char *v, const char *e, char open)
{
    v = jws(v, e);
    if (!v || v >= e || *v != open) return false;
    it->p = v + 1;
    it->e = e;
    it->first = true;
    return true;
}

static bool jit_sep(jit_t *it, char close)
{
    const char *p = jws(it->p, it->e);
    if (!p || p >= it->e) return false;
    if (*p == close) return false;
    if (!it->first) {
        if (*p != ',') return false;
        p = jws(p + 1, it->e);
        if (!p || p >= it->e) return false;
    }
    it->first = false;
    it->p = p;
    return true;
}

/* The next member of an object: the key (without its quotes, raw) and the value. */
static bool jobj_next(jit_t *it, const char **k, size_t *klen, const char **val)
{
    if (!jit_sep(it, '}')) return false;
    const char *p = it->p;
    if (*p != '"') return false;
    const char *ke = jstr_end(p, it->e);
    if (!ke) return false;
    *k = p + 1;
    *klen = (size_t)(ke - 1 - (p + 1));
    p = jws(ke, it->e);
    if (!p || p >= it->e || *p != ':') return false;
    p = jws(p + 1, it->e);
    const char *ve = jskip(p, it->e);
    if (!ve) return false;
    *val = p;
    it->p = ve;
    return true;
}

static bool jarr_next(jit_t *it, const char **val)
{
    if (!jit_sep(it, ']')) return false;
    const char *ve = jskip(it->p, it->e);
    if (!ve) return false;
    *val = it->p;
    it->p = ve;
    return true;
}

static bool keq(const char *k, size_t klen, const char *key)
{
    return strlen(key) == klen && memcmp(k, key, klen) == 0;
}

/* The value of a top level key of the object at obj, NULL when it has none. */
static const char *jget(const char *obj, const char *e, const char *key)
{
    jit_t it;
    if (!jit_begin(&it, obj, e, '{')) return NULL;
    const char *k, *v;
    size_t kl;
    while (jobj_next(&it, &k, &kl, &v)) {
        if (keq(k, kl, key)) return v;
    }
    return NULL;
}

static bool jis(const char *v, const char *e, char c)
{
    v = jws(v, e);
    return v && v < e && *v == c;
}

static bool jnull(const char *v, const char *e)
{
    v = jws(v, e);
    return v && e - v >= 4 && memcmp(v, "null", 4) == 0;
}

static void put_utf8(char **o, char *oe, unsigned cp)
{
    char b[4];
    int n;
    if (cp < 0x80) { b[0] = (char)cp; n = 1; }
    else if (cp < 0x800) { b[0] = (char)(0xC0 | (cp >> 6)); b[1] = (char)(0x80 | (cp & 0x3F)); n = 2; }
    else if (cp < 0x10000) {
        b[0] = (char)(0xE0 | (cp >> 12)); b[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); b[2] = (char)(0x80 | (cp & 0x3F)); n = 3;
    } else {
        b[0] = (char)(0xF0 | (cp >> 18)); b[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        b[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); b[3] = (char)(0x80 | (cp & 0x3F)); n = 4;
    }
    if (*o + n >= oe) return;   /* no room: a whole character or none */
    memcpy(*o, b, (size_t)n);
    *o += n;
}

static unsigned hex4(const char *p)
{
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
        else return 0xFFFFFFFFu;
    }
    return v;
}

/* A string value, unescaped, as UTF-8 into out[n]. false when v is not a string. */
static bool jstr(const char *v, const char *e, char *out, size_t n)
{
    v = jws(v, e);
    if (!v || v >= e || *v != '"' || n == 0) return false;
    const char *se = jstr_end(v, e);
    if (!se) return false;
    se--;   /* the closing quote */
    char *o = out, *oe = out + n;
    for (const char *p = v + 1; p < se; p++) {
        if (*p != '\\') {
            if (o + 1 < oe) *o++ = *p;
            continue;
        }
        if (++p >= se) break;
        switch (*p) {
        case 'n': case 't': case 'r': case 'b': case 'f': if (o + 1 < oe) *o++ = ' '; break;
        case 'u': {
            if (se - p < 5) { p = se; break; }
            unsigned cp = hex4(p + 1);
            p += 4;
            if (cp == 0xFFFFFFFFu) break;
            if (cp >= 0xD800 && cp < 0xDC00 && se - p >= 7 && p[1] == '\\' && p[2] == 'u') {
                unsigned lo = hex4(p + 3);
                if (lo >= 0xDC00 && lo < 0xE000) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    p += 6;
                }
            }
            put_utf8(&o, oe, cp);
            break;
        }
        default: if (o + 1 < oe) *o++ = *p; break;   /* \" \\ \/ */
        }
    }
    /* never end inside a UTF-8 sequence that was cut by the room */
    *o = '\0';
    while (o > out && ((unsigned char)o[-1] & 0xC0) == 0x80) o--;
    if (o > out && ((unsigned char)o[-1] & 0xC0) == 0xC0) {
        unsigned char lead = (unsigned char)o[-1];
        size_t need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
        size_t have = strlen(o - 1);
        if (have < need) o[-1] = '\0';
    }
    return true;
}

static bool jnum(const char *v, const char *e, double *d)
{
    v = jws(v, e);
    if (!v || v >= e) return false;
    char b[40];
    size_t n = 0;
    while (v + n < e && n < sizeof(b) - 1 && (strchr("+-.0123456789eE", v[n]) != NULL)) {
        b[n] = v[n];
        n++;
    }
    if (n == 0) return false;
    b[n] = '\0';
    char *end;
    double x = strtod(b, &end);
    if (end == b) return false;
    *d = x;
    return true;
}

static bool jbool(const char *v, const char *e, bool *b)
{
    v = jws(v, e);
    if (v && e - v >= 4 && memcmp(v, "true", 4) == 0) { *b = true; return true; }
    if (v && e - v >= 5 && memcmp(v, "false", 5) == 0) { *b = false; return true; }
    return false;
}

/* UTF-8 to ASCII for the fonts: Latin-1 letters lose their accents (ä ae, ß ss, å aa, ø oe), the degree sign stays, anything
 * else is dropped. */
static void translit(const char *in, char *out, size_t n)
{
    static const char *const l1[64] = {
        /* C0 */ "A", "A", "A", "A", "AE", "AA", "AE", "C", "E", "E", "E", "E", "I", "I", "I", "I",
        /* D0 */ "D", "N", "O", "O", "O", "O", "OE", "x", "OE", "U", "U", "U", "UE", "Y", "TH", "ss",
        /* E0 */ "a", "a", "a", "a", "ae", "aa", "ae", "c", "e", "e", "e", "e", "i", "i", "i", "i",
        /* F0 */ "d", "n", "o", "o", "o", "o", "oe", "/", "oe", "u", "u", "u", "ue", "y", "th", "y",
    };
    size_t o = 0;
    const unsigned char *p = (const unsigned char *)in;
    while (*p && o + 1 < n) {
        if (*p < 0x80) { out[o++] = (char)*p++; continue; }
        unsigned cp = 0;
        int len = (*p >= 0xF0) ? 4 : (*p >= 0xE0) ? 3 : (*p >= 0xC0) ? 2 : 1;
        if (len == 2 && (p[1] & 0xC0) == 0x80) cp = ((unsigned)(p[0] & 0x1F) << 6) | (p[1] & 0x3F);
        const char *rep = NULL;
        if (cp >= 0xC0 && cp <= 0xFF) rep = l1[cp - 0xC0];
        else if (cp == 0xB0) {   /* degree sign, in the fonts */
            if (o + 2 < n) { out[o++] = (char)0xC2; out[o++] = (char)0xB0; }
        } else if (cp == 0xB5) rep = "u";
        else if (cp == 0xB2) rep = "2";
        else if (cp == 0xB3) rep = "3";
        if (rep) {
            size_t rl = strlen(rep);
            if (o + rl < n) { memcpy(out + o, rep, rl); o += rl; }
            else break;
        }
        for (int i = 0; i < len && *p; i++) p++;
    }
    out[o] = '\0';
}

static void upcase(char *s)
{
    for (; *s; s++) if (*s >= 'a' && *s <= 'z') *s = (char)(*s - 32);
}

static void cpy(char *d, size_t n, const char *s)
{
    if (!n) return;
    size_t l = strlen(s);
    if (l >= n) l = n - 1;
    memcpy(d, s, l);
    d[l] = '\0';
}

/* ---- Entities ---- */

static const struct { const char *domain; knob_home_kind_t kind; } s_domains[] = {
    { "light", KNOB_HOME_LIGHT },        { "switch", KNOB_HOME_SWITCH },       { "input_boolean", KNOB_HOME_SWITCH },
    { "automation", KNOB_HOME_SWITCH },  { "fan", KNOB_HOME_FAN },             { "cover", KNOB_HOME_COVER },
    { "climate", KNOB_HOME_CLIMATE },    { "media_player", KNOB_HOME_MEDIA },  { "input_number", KNOB_HOME_NUMBER },
    { "number", KNOB_HOME_NUMBER },      { "scene", KNOB_HOME_SCENE },         { "script", KNOB_HOME_SCENE },
    { "button", KNOB_HOME_SCENE },       { "input_button", KNOB_HOME_SCENE },  { "lock", KNOB_HOME_LOCK },
    { "sensor", KNOB_HOME_SENSOR },      { "binary_sensor", KNOB_HOME_SENSOR },
};

static void domain_of(const char *id, char *out, size_t n)
{
    const char *dot = id ? strchr(id, '.') : NULL;
    size_t l = dot ? (size_t)(dot - id) : 0;
    if (l >= n) l = n - 1;
    memcpy(out, id, l);
    out[l] = '\0';
}

knob_home_kind_t knob_home_kind(const char *entity_id)
{
    if (!entity_id) return KNOB_HOME_UNKNOWN;
    char d[24];
    domain_of(entity_id, d, sizeof(d));
    for (size_t i = 0; i < sizeof(s_domains) / sizeof(s_domains[0]); i++) {
        if (!strcmp(d, s_domains[i].domain)) return s_domains[i].kind;
    }
    return KNOB_HOME_UNKNOWN;
}

bool knob_home_id_ok(const char *entity_id)
{
    if (!entity_id || knob_home_kind(entity_id) == KNOB_HOME_UNKNOWN) return false;
    size_t l = strlen(entity_id);
    if (l >= KNOB_HOME_ID_MAX) return false;
    const char *o = strchr(entity_id, '.') + 1;
    if (!*o) return false;
    for (; *o; o++) {
        if (!((*o >= 'a' && *o <= 'z') || (*o >= '0' && *o <= '9') || *o == '_')) return false;
    }
    return true;
}

int knob_home_split_ids(const char *list, char ids[][KNOB_HOME_ID_MAX], int max)
{
    int n = 0;
    const char *p = list;
    while (p && *p && n < max) {
        while (*p == ' ' || *p == ',' || *p == '\t') p++;
        const char *s = p;
        while (*p && *p != ',') p++;
        const char *e = p;
        while (e > s && (e[-1] == ' ' || e[-1] == '\t')) e--;
        size_t l = (size_t)(e - s);
        if (l > 0 && l < KNOB_HOME_ID_MAX) {
            char id[KNOB_HOME_ID_MAX];
            memcpy(id, s, l);
            id[l] = '\0';
            if (knob_home_id_ok(id)) memcpy(ids[n++], id, l + 1);
        }
    }
    return n;
}

bool knob_home_parse_url(const char *url, bool *tls, char *host, size_t host_n, uint16_t *port)
{
    if (!url || !host || host_n < 2) return false;
    while (*url == ' ') url++;
    const char *p;
    if (!strncmp(url, "http://", 7)) { *tls = false; p = url + 7; }
    else if (!strncmp(url, "https://", 8)) { *tls = true; p = url + 8; }
    else if (!strncmp(url, "ws://", 5)) { *tls = false; p = url + 5; }
    else if (!strncmp(url, "wss://", 6)) { *tls = true; p = url + 6; }
    else return false;
    const char *s = p;
    if (*p == '[') {   /* [IPv6] */
        const char *c = strchr(p, ']');
        if (!c) return false;
        s = p + 1;
        p = c;
        size_t l = (size_t)(p - s);
        if (l == 0 || l >= host_n) return false;
        memcpy(host, s, l);
        host[l] = '\0';
        p++;
    } else {
        while (*p && *p != ':' && *p != '/' && *p != ' ') p++;
        size_t l = (size_t)(p - s);
        if (l == 0 || l >= host_n) return false;
        memcpy(host, s, l);
        host[l] = '\0';
    }
    *port = *tls ? 443 : 80;
    if (*p == ':') {
        char *end;
        long v = strtol(p + 1, &end, 10);
        if (end == p + 1 || v <= 0 || v > 65535) return false;
        *port = (uint16_t)v;
        p = end;
    }
    return *p == '\0' || *p == '/' || *p == ' ';
}

void knob_home_ent_init(knob_home_ent_t *e, const char *entity_id)
{
    memset(e, 0, sizeof(*e));
    cpy(e->id, sizeof(e->id), entity_id ? entity_id : "");
    e->kind = (uint8_t)knob_home_kind(e->id);
}

static void clear_attrs(knob_home_ent_t *e)
{
    char id[KNOB_HOME_ID_MAX], state[sizeof(e->state)];
    uint8_t kind = e->kind;
    bool known = e->known;
    memcpy(id, e->id, sizeof(id));
    memcpy(state, e->state, sizeof(state));
    memset(e, 0, sizeof(*e));
    memcpy(e->id, id, sizeof(id));
    memcpy(e->state, state, sizeof(state));
    e->kind = kind;
    e->known = known;
}

/* One attribute: set it from v, or clear it when v is NULL (removed) or null. */
static void attr(knob_home_ent_t *e, const char *k, size_t kl, const char *v, const char *end)
{
    bool clear = !v || jnull(v, end);
    double d = 0;
    bool num = !clear && jnum(v, end, &d);
    char s[64];
    switch (e->kind) {
    case KNOB_HOME_LIGHT:
        if (keq(k, kl, "brightness")) {
            e->has_level = num;
            e->level = num ? d : 0;
            if (num) e->dimmable = true;
            return;
        }
        if (keq(k, kl, "rgb_color")) {
            e->has_rgb = false;
            jit_t it;
            const char *x;
            double c[3];
            int i = 0;
            if (!clear && jit_begin(&it, v, end, '[')) {
                while (i < 3 && jarr_next(&it, &x) && jnum(x, end, &c[i])) i++;
            }
            if (i == 3) {
                e->rgb = ((uint32_t)(c[0] < 0 ? 0 : c[0] > 255 ? 255 : c[0]) << 16) |
                         ((uint32_t)(c[1] < 0 ? 0 : c[1] > 255 ? 255 : c[1]) << 8) | (uint32_t)(c[2] < 0 ? 0 : c[2] > 255 ? 255 : c[2]);
                e->has_rgb = true;
            }
            return;
        }
        if (keq(k, kl, "supported_color_modes")) {
            jit_t it;
            const char *x;
            if (!clear && jit_begin(&it, v, end, '[')) {
                bool dim = false;
                while (jarr_next(&it, &x)) {
                    if (jstr(x, end, s, sizeof(s)) && strcmp(s, "onoff") != 0) dim = true;
                }
                e->dimmable = dim;
            }
            return;
        }
        break;
    case KNOB_HOME_FAN:
        if (keq(k, kl, "percentage")) { e->has_level = num; e->level = num ? d : 0; return; }
        if (keq(k, kl, "percentage_step")) { e->has_step = num && d > 0; e->step = num ? d : 0; return; }
        break;
    case KNOB_HOME_COVER:
        if (keq(k, kl, "current_position")) { e->has_level = num; e->level = num ? d : 0; return; }
        break;
    case KNOB_HOME_MEDIA:
        if (keq(k, kl, "volume_level")) { e->has_level = num; e->level = num ? d : 0; return; }
        if (keq(k, kl, "is_volume_muted")) { bool b = false; e->muted = !clear && jbool(v, end, &b) && b; return; }
        if (keq(k, kl, "media_title")) {
            e->title[0] = '\0';
            if (!clear && jstr(v, end, s, sizeof(s))) translit(s, e->title, sizeof(e->title));
            return;
        }
        if (keq(k, kl, "media_artist")) {
            e->artist[0] = '\0';
            if (!clear && jstr(v, end, s, sizeof(s))) translit(s, e->artist, sizeof(e->artist));
            return;
        }
        break;
    case KNOB_HOME_CLIMATE:
        if (keq(k, kl, "temperature")) { e->has_level = num; e->level = num ? d : 0; return; }
        if (keq(k, kl, "current_temperature")) { e->has_current = num; e->current = num ? d : 0; return; }
        if (keq(k, kl, "min_temp")) { e->has_min = num; e->min = num ? d : 0; return; }
        if (keq(k, kl, "max_temp")) { e->has_max = num; e->max = num ? d : 0; return; }
        if (keq(k, kl, "target_temp_step")) { e->has_step = num && d > 0; e->step = num ? d : 0; return; }
        if (keq(k, kl, "hvac_action")) {
            e->action[0] = '\0';
            if (!clear && jstr(v, end, s, sizeof(s))) cpy(e->action, sizeof(e->action), s);
            return;
        }
        break;
    case KNOB_HOME_NUMBER:
        if (keq(k, kl, "min")) { e->has_min = num; e->min = num ? d : 0; return; }
        if (keq(k, kl, "max")) { e->has_max = num; e->max = num ? d : 0; return; }
        if (keq(k, kl, "step")) { e->has_step = num && d > 0; e->step = num ? d : 0; return; }
        break;
    default:
        break;
    }
    if (keq(k, kl, "friendly_name")) {
        e->name[0] = '\0';
        if (!clear && jstr(v, end, s, sizeof(s))) translit(s, e->name, sizeof(e->name));
    } else if (keq(k, kl, "unit_of_measurement")) {
        e->unit[0] = '\0';
        if (!clear && jstr(v, end, s, sizeof(s))) translit(s, e->unit, sizeof(e->unit));
    } else if (keq(k, kl, "supported_features")) {
        e->features = num && d >= 0 ? (uint32_t)d : 0;
    }
}

static void attrs(knob_home_ent_t *e, const char *obj, const char *end)
{
    jit_t it;
    const char *k, *v;
    size_t kl;
    if (!jit_begin(&it, obj, end, '{')) return;
    while (jobj_next(&it, &k, &kl, &v)) attr(e, k, kl, v, end);
}

static void set_state(knob_home_ent_t *e, const char *v, const char *end)
{
    char s[64];
    if (jstr(v, end, s, sizeof(s))) cpy(e->state, sizeof(e->state), s);
}

static knob_home_ent_t *find(knob_home_ent_t *ents, int n, const char *k, size_t kl)
{
    for (int i = 0; i < n; i++) {
        if (keq(k, kl, ents[i].id)) return &ents[i];
    }
    return NULL;
}

int knob_home_apply(knob_home_ent_t *ents, int n, const char *json, size_t len)
{
    if (!json) return -1;
    const char *end = json + len;
    const char *p = jws(json, end);
    if (!p || p >= end || *p != '{') return -1;
    const char *ev = jget(p, end, "event");
    const char *obj = (ev && jis(ev, end, '{')) ? ev : p;
    const char *a = jget(obj, end, "a"), *c = jget(obj, end, "c"), *r = jget(obj, end, "r");
    if (!a && !c && !r) return -1;
    int changed = 0;
    jit_t it;
    const char *k, *v;
    size_t kl;
    if (a && jit_begin(&it, a, end, '{')) {
        while (jobj_next(&it, &k, &kl, &v)) {
            knob_home_ent_t *e = find(ents, n, k, kl);
            if (!e) continue;
            e->state[0] = '\0';
            clear_attrs(e);
            e->known = true;
            const char *s = jget(v, end, "s");
            if (s) set_state(e, s, end);
            const char *at = jget(v, end, "a");
            if (at) attrs(e, at, end);
            changed++;
        }
    }
    if (c && jit_begin(&it, c, end, '{')) {
        while (jobj_next(&it, &k, &kl, &v)) {
            knob_home_ent_t *e = find(ents, n, k, kl);
            if (!e) continue;
            const char *plus = jget(v, end, "+");
            if (plus) {
                const char *s = jget(plus, end, "s");
                if (s) set_state(e, s, end);
                const char *at = jget(plus, end, "a");
                if (at) attrs(e, at, end);
            }
            const char *minus = jget(v, end, "-");
            const char *ma = minus ? jget(minus, end, "a") : NULL;
            jit_t ai;
            const char *x;
            char key[48];
            if (ma && jit_begin(&ai, ma, end, '[')) {
                while (jarr_next(&ai, &x)) {
                    if (jstr(x, end, key, sizeof(key))) attr(e, key, strlen(key), NULL, end);
                }
            }
            changed++;
        }
    }
    if (r && jit_begin(&it, r, end, '[')) {
        while (jarr_next(&it, &v)) {
            char id[KNOB_HOME_ID_MAX];
            if (!jstr(v, end, id, sizeof(id))) continue;
            knob_home_ent_t *e = find(ents, n, id, strlen(id));
            if (!e) continue;
            char keep[KNOB_HOME_ID_MAX];
            memcpy(keep, e->id, sizeof(keep));
            knob_home_ent_init(e, keep);
            changed++;
        }
    }
    return changed;
}

bool knob_home_config_temp_unit(const char *json, size_t len, char *out, size_t n)
{
    if (!json) return false;
    const char *end = json + len;
    const char *res = jget(json, end, "result");
    const char *us = res ? jget(res, end, "unit_system") : NULL;
    const char *t = us ? jget(us, end, "temperature") : NULL;
    char s[16];
    if (!t || !jstr(t, end, s, sizeof(s))) return false;
    translit(s, out, n);
    return true;
}

bool knob_home_msg_type(const char *json, size_t len, char *type, size_t n, int *id)
{
    if (!json) return false;
    const char *end = json + len;
    const char *t = jget(json, end, "type");
    if (!t || !jstr(t, end, type, n)) return false;
    double d = 0;
    const char *i = jget(json, end, "id");
    if (id) *id = (i && jnum(i, end, &d)) ? (int)d : 0;
    return true;
}

bool knob_home_msg_success(const char *json, size_t len)
{
    if (!json) return false;
    const char *end = json + len;
    const char *s = jget(json, end, "success");
    bool b = false;
    return s && jbool(s, end, &b) && b;
}

/* ---- Rules per kind ---- */

#define FAN_SET_SPEED 1u
#define COVER_OPEN 1u
#define COVER_CLOSE 2u
#define COVER_SET_POSITION 4u
#define COVER_STOP 8u
#define CLIMATE_TARGET_TEMPERATURE 1u
#define CLIMATE_TURN_OFF 128u
#define CLIMATE_TURN_ON 256u
#define MEDIA_VOLUME_SET 4u

static bool st(const knob_home_ent_t *e, const char *s) { return !strcmp(e->state, s); }

bool knob_home_unavailable(const knob_home_ent_t *e)
{
    return e->known && st(e, "unavailable");
}

bool knob_home_adjustable(const knob_home_ent_t *e)
{
    switch (e->kind) {
    case KNOB_HOME_LIGHT: return e->dimmable;
    case KNOB_HOME_FAN: return (e->features & FAN_SET_SPEED) != 0;
    case KNOB_HOME_COVER: return (e->features & COVER_SET_POSITION) != 0;
    case KNOB_HOME_CLIMATE: return (e->features & CLIMATE_TARGET_TEMPERATURE) != 0 && e->has_level;
    case KNOB_HOME_MEDIA: return (e->features & MEDIA_VOLUME_SET) != 0;
    case KNOB_HOME_NUMBER: return true;
    default: return false;
    }
}

bool knob_home_value(const knob_home_ent_t *e, double *v)
{
    if (!e->known || knob_home_unavailable(e)) return false;
    switch (e->kind) {
    case KNOB_HOME_LIGHT:
        if (!st(e, "on")) { *v = 0; return true; }
        *v = e->has_level ? round(e->level * 100.0 / 255.0) : 100;
        if (e->has_level && e->level > 0 && *v < 1) *v = 1;
        return true;
    case KNOB_HOME_FAN:
        if (!st(e, "on")) { *v = 0; return true; }
        *v = e->has_level ? e->level : 100;
        return true;
    case KNOB_HOME_COVER:
        if (e->has_level) { *v = e->level; return true; }
        if (st(e, "open")) { *v = 100; return true; }
        if (st(e, "closed")) { *v = 0; return true; }
        return false;
    case KNOB_HOME_CLIMATE:
        if (!e->has_level) return false;
        *v = e->level;
        return true;
    case KNOB_HOME_MEDIA:
        if (!e->has_level) return false;
        *v = round(e->level * 100.0);
        return true;
    case KNOB_HOME_NUMBER: {
        char *end;
        double d = strtod(e->state, &end);
        if (end == e->state) return false;
        *v = d;
        return true;
    }
    default:
        return false;
    }
}

void knob_home_range(const knob_home_ent_t *e, double *lo, double *hi, double *step)
{
    *lo = 0;
    *hi = 100;
    *step = 5;
    switch (e->kind) {
    case KNOB_HOME_FAN: *step = e->has_step ? e->step : 10; break;
    case KNOB_HOME_MEDIA: *step = 2; break;
    case KNOB_HOME_CLIMATE:
        *lo = e->has_min ? e->min : 7;
        *hi = e->has_max ? e->max : 35;
        *step = e->has_step ? e->step : 0.5;
        break;
    case KNOB_HOME_NUMBER:
        *lo = e->has_min ? e->min : 0;
        *hi = e->has_max ? e->max : 100;
        *step = e->has_step ? e->step : 1;
        break;
    default: break;
    }
    if (*hi < *lo) { double t = *hi; *hi = *lo; *lo = t; }
    if (*step <= 0) *step = 1;
}

double knob_home_adjust(const knob_home_ent_t *e, double from, int clicks)
{
    double lo, hi, step;
    knob_home_range(e, &lo, &hi, &step);
    double v = from + clicks * step;
    v = lo + round((v - lo) / step) * step;   /* on the step grid from the low end, so 33.3 % fan steps stay on it */
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    if (fabs(v) < 1e-9) v = 0;
    return v;
}

static void call(knob_home_call_t *c, const char *domain, const char *service, const char *data)
{
    cpy(c->domain, sizeof(c->domain), domain);
    cpy(c->service, sizeof(c->service), service);
    cpy(c->data, sizeof(c->data), data ? data : "{}");
}

bool knob_home_call_set(const knob_home_ent_t *e, double v, knob_home_call_t *out)
{
    char d[16], b[64];
    domain_of(e->id, d, sizeof(d));
    switch (e->kind) {
    case KNOB_HOME_LIGHT:
        if (v <= 0) { call(out, d, "turn_off", NULL); return true; }
        snprintf(b, sizeof(b), "{\"brightness_pct\":%d}", (int)lround(v > 100 ? 100 : v));
        call(out, d, "turn_on", b);
        return true;
    case KNOB_HOME_FAN:
        if (v <= 0) { call(out, d, "turn_off", NULL); return true; }
        snprintf(b, sizeof(b), "{\"percentage\":%d}", (int)lround(v > 100 ? 100 : v));
        call(out, d, "set_percentage", b);
        return true;
    case KNOB_HOME_COVER:
        snprintf(b, sizeof(b), "{\"position\":%d}", (int)lround(v < 0 ? 0 : v > 100 ? 100 : v));
        call(out, d, "set_cover_position", b);
        return true;
    case KNOB_HOME_CLIMATE:
        snprintf(b, sizeof(b), "{\"temperature\":%.1f}", v);
        call(out, d, "set_temperature", b);
        return true;
    case KNOB_HOME_MEDIA:
        snprintf(b, sizeof(b), "{\"volume_level\":%.2f}", (v < 0 ? 0 : v > 100 ? 100 : v) / 100.0);
        call(out, d, "volume_set", b);
        return true;
    case KNOB_HOME_NUMBER:
        snprintf(b, sizeof(b), "{\"value\":%.6g}", v);
        call(out, d, "set_value", b);
        return true;
    default:
        return false;
    }
}

bool knob_home_call_press(const knob_home_ent_t *e, knob_home_call_t *out)
{
    char d[16];
    domain_of(e->id, d, sizeof(d));
    if (!e->known || knob_home_unavailable(e)) return false;
    switch (e->kind) {
    case KNOB_HOME_LIGHT:
    case KNOB_HOME_SWITCH:
    case KNOB_HOME_FAN:
        call(out, d, "toggle", NULL);
        return true;
    case KNOB_HOME_COVER:
        if ((st(e, "opening") || st(e, "closing")) && (e->features & COVER_STOP)) call(out, d, "stop_cover", NULL);
        else if (st(e, "closed") || st(e, "closing")) call(out, d, "open_cover", NULL);
        else call(out, d, "close_cover", NULL);
        return true;
    case KNOB_HOME_CLIMATE:
        if (st(e, "off") && (e->features & CLIMATE_TURN_ON)) { call(out, d, "turn_on", NULL); return true; }
        if (!st(e, "off") && (e->features & CLIMATE_TURN_OFF)) { call(out, d, "turn_off", NULL); return true; }
        return false;
    case KNOB_HOME_MEDIA:
        call(out, d, "media_play_pause", NULL);
        return true;
    case KNOB_HOME_SCENE:
        call(out, d, (!strcmp(d, "button") || !strcmp(d, "input_button")) ? "press" : "turn_on", NULL);
        return true;
    case KNOB_HOME_LOCK:
        call(out, d, st(e, "locked") ? "unlock" : "lock", NULL);
        return true;
    default:
        return false;
    }
}

bool knob_home_press_confirms(const knob_home_ent_t *e)
{
    return e->kind == KNOB_HOME_LOCK;
}

size_t knob_home_call_json(const knob_home_call_t *c, const char *entity_id, int id, char *out, size_t n)
{
    int l = snprintf(out, n,
                     "{\"id\":%d,\"type\":\"call_service\",\"domain\":\"%s\",\"service\":\"%s\",\"service_data\":%s,"
                     "\"target\":{\"entity_id\":\"%s\"}}",
                     id, c->domain, c->service, c->data[0] ? c->data : "{}", entity_id);
    return (l > 0 && (size_t)l < n) ? (size_t)l : 0;
}

size_t knob_home_subscribe_json(char ids[][KNOB_HOME_ID_MAX], int count, int id, char *out, size_t n)
{
    int l = snprintf(out, n, "{\"id\":%d,\"type\":\"subscribe_entities\",\"entity_ids\":[", id);
    if (l <= 0 || (size_t)l >= n) return 0;
    size_t o = (size_t)l;
    for (int i = 0; i < count; i++) {
        l = snprintf(out + o, n - o, "%s\"%s\"", i ? "," : "", ids[i]);
        if (l <= 0 || (size_t)l >= n - o) return 0;
        o += (size_t)l;
    }
    l = snprintf(out + o, n - o, "]}");
    if (l <= 0 || (size_t)l >= n - o) return 0;
    return o + (size_t)l;
}

/* ---- The view ---- */

static void name_from_id(const char *id, char *out, size_t n)
{
    const char *o = strchr(id, '.');
    cpy(out, n, o ? o + 1 : id);
    for (char *p = out; *p; p++) if (*p == '_') *p = ' ';
}

static void upper_state(const char *s, char *out, size_t n)
{
    cpy(out, n, s);
    for (char *p = out; *p; p++) if (*p == '_') *p = ' ';
    upcase(out);
}

static uint8_t decimals_for(double step)
{
    if (step <= 0) return 0;
    if (fabs(step - round(step)) < 1e-9) return 0;
    if (fabs(step * 10 - round(step * 10)) < 1e-6) return 1;
    return 2;
}

void knob_home_format(const knob_home_view_t *v, double value, char *out, size_t n)
{
    if (v->decimals == 0) snprintf(out, n, "%.0f%s", value, v->suffix);
    else if (v->decimals == 1) snprintf(out, n, "%.1f%s", value, v->suffix);
    else snprintf(out, n, "%.2f%s", value, v->suffix);
}

void knob_home_view(const knob_home_ent_t *e, const char *name, const char *temp_unit, knob_home_view_t *v)
{
    memset(v, 0, sizeof(*v));
    v->kind = e->kind;
    if (name && name[0]) translit(name, v->name, sizeof(v->name));
    else if (e->name[0]) cpy(v->name, sizeof(v->name), e->name);
    else name_from_id(e->id, v->name, sizeof(v->name));
    upcase(v->name);
    v->known = e->known;
    v->available = !knob_home_unavailable(e);
    cpy(v->value, sizeof(v->value), "---");
    if (!e->known) {
        cpy(v->line, sizeof(v->line), "WAITING");
        return;
    }
    if (!v->available) {
        cpy(v->line, sizeof(v->line), "UNAVAILABLE");
        return;
    }
    v->adjustable = knob_home_adjustable(e);
    double x;
    if (v->adjustable && knob_home_value(e, &x)) {
        v->has_value = true;
        v->v = x;
        knob_home_range(e, &v->lo, &v->hi, &v->step);
        v->decimals = decimals_for(v->step);
    }
    knob_home_call_t c;
    v->press_acts = knob_home_call_press(e, &c);
    bool on = st(e, "on");
    switch (e->kind) {
    case KNOB_HOME_LIGHT:
    case KNOB_HOME_FAN:
        v->on = on;
        cpy(v->suffix, sizeof(v->suffix), "%");
        if (v->has_value && on) knob_home_format(v, v->v, v->value, sizeof(v->value));
        else cpy(v->value, sizeof(v->value), on ? "ON" : st(e, "off") ? "OFF" : "---");
        cpy(v->line, sizeof(v->line), on ? "PRESS: OFF" : "PRESS: ON");
        if (e->kind == KNOB_HOME_LIGHT && on && e->has_rgb) v->color = e->rgb;
        break;
    case KNOB_HOME_SWITCH:
        v->on = on;
        cpy(v->value, sizeof(v->value), on ? "ON" : st(e, "off") ? "OFF" : "---");
        cpy(v->line, sizeof(v->line), on ? "PRESS: OFF" : "PRESS: ON");
        break;
    case KNOB_HOME_COVER:
        v->on = !st(e, "closed");
        cpy(v->suffix, sizeof(v->suffix), "%");
        if (v->has_value) knob_home_format(v, v->v, v->value, sizeof(v->value));
        else upper_state(e->state, v->value, sizeof(v->value));
        upper_state(e->state, v->line, sizeof(v->line));
        break;
    case KNOB_HOME_CLIMATE: {
        v->on = !st(e, "off");
        if (v->has_value) knob_home_format(v, v->v, v->value, sizeof(v->value));
        else upper_state(e->state, v->value, sizeof(v->value));
        cpy(v->unit, sizeof(v->unit), temp_unit && temp_unit[0] ? temp_unit : "\xC2\xB0");
        char mode[16];
        upper_state(e->state, mode, sizeof(mode));
        if (e->has_current) snprintf(v->line, sizeof(v->line), "%s \xE2\x80\xA2 NOW %.1f\xC2\xB0", mode, e->current);
        else cpy(v->line, sizeof(v->line), mode);
        break;
    }
    case KNOB_HOME_MEDIA:
        v->on = st(e, "playing");
        cpy(v->suffix, sizeof(v->suffix), "%");
        if (e->muted) cpy(v->value, sizeof(v->value), "MUTED");
        else if (v->has_value) knob_home_format(v, v->v, v->value, sizeof(v->value));
        else upper_state(e->state, v->value, sizeof(v->value));
        if (e->title[0]) cpy(v->line, sizeof(v->line), e->title);
        else upper_state(e->state, v->line, sizeof(v->line));
        break;
    case KNOB_HOME_NUMBER:
        v->on = true;
        if (v->has_value) knob_home_format(v, v->v, v->value, sizeof(v->value));
        cpy(v->unit, sizeof(v->unit), e->unit);
        if (v->has_value) {
            char lo[12], hi[12];
            knob_home_view_t t = *v;
            t.suffix[0] = '\0';
            knob_home_format(&t, v->lo, lo, sizeof(lo));
            knob_home_format(&t, v->hi, hi, sizeof(hi));
            snprintf(v->line, sizeof(v->line), "%s .. %s", lo, hi);
        }
        break;
    case KNOB_HOME_SCENE: {
        char d[16];
        domain_of(e->id, d, sizeof(d));
        bool script = !strcmp(d, "script");
        v->on = script && on;
        cpy(v->value, sizeof(v->value), script ? (on ? "RUNNING" : "SCRIPT") : !strcmp(d, "scene") ? "SCENE" : "BUTTON");
        cpy(v->line, sizeof(v->line), !strcmp(d, "scene") ? "PRESS TO SET" : "PRESS TO RUN");
        break;
    }
    case KNOB_HOME_LOCK:
        v->on = !st(e, "locked");
        upper_state(e->state, v->value, sizeof(v->value));
        v->confirms = true;
        cpy(v->confirm, sizeof(v->confirm), st(e, "locked") ? "UNLOCK" : "LOCK");
        snprintf(v->line, sizeof(v->line), "PRESS: %s", v->confirm);
        break;
    case KNOB_HOME_SENSOR: {
        v->on = on;
        char *end;
        double n = strtod(e->state, &end);
        if (end != e->state && *end == '\0') {
            if (fabs(n - round(n)) < 1e-9 || fabs(n) >= 1000) snprintf(v->value, sizeof(v->value), "%.0f", n);
            else if (fabs(n) >= 100) snprintf(v->value, sizeof(v->value), "%.0f", n);
            else snprintf(v->value, sizeof(v->value), "%.1f", n);
        } else if (st(e, "unknown")) {
            cpy(v->value, sizeof(v->value), "---");
        } else {
            upper_state(e->state, v->value, sizeof(v->value));
        }
        cpy(v->unit, sizeof(v->unit), e->unit);
        break;
    }
    default:
        upper_state(e->state, v->value, sizeof(v->value));
        break;
    }
}

/* ---- Demo ---- */

void knob_home_demo(knob_home_ent_t *e, int i)
{
    static const char *const ids[KNOB_HOME_DEMO_COUNT] = {
        "light.saloon", "fan.cabin", "cover.hatch_blind", "climate.heater",
        "media_player.stereo", "input_number.fridge", "scene.evening", "lock.companionway",
    };
    static const char *const names[KNOB_HOME_DEMO_COUNT] = {
        "Saloon", "Cabin fan", "Hatch blind", "Heater", "Stereo", "Fridge", "Evening", "Companionway",
    };
    if (i < 0 || i >= KNOB_HOME_DEMO_COUNT) i = 0;
    knob_home_ent_init(e, ids[i]);
    e->known = true;
    cpy(e->name, sizeof(e->name), names[i]);
    switch (i) {
    case 0: cpy(e->state, sizeof(e->state), "on"); e->dimmable = true; e->has_level = true; e->level = 166;
            e->has_rgb = true; e->rgb = 0xFFCF87; break;
    case 1: cpy(e->state, sizeof(e->state), "on"); e->features = FAN_SET_SPEED; e->has_level = true; e->level = 66.67;
            e->has_step = true; e->step = 33.333333; break;
    case 2: cpy(e->state, sizeof(e->state), "open"); e->features = COVER_OPEN | COVER_CLOSE | COVER_SET_POSITION | COVER_STOP;
            e->has_level = true; e->level = 40; break;
    case 3: cpy(e->state, sizeof(e->state), "heat"); e->features = CLIMATE_TARGET_TEMPERATURE | CLIMATE_TURN_ON | CLIMATE_TURN_OFF;
            e->has_level = true; e->level = 20.5; e->has_current = true; e->current = 18.4; e->has_min = e->has_max = true;
            e->min = 7; e->max = 30; e->has_step = true; e->step = 0.5; cpy(e->action, sizeof(e->action), "heating"); break;
    case 4: cpy(e->state, sizeof(e->state), "playing"); e->features = MEDIA_VOLUME_SET; e->has_level = true; e->level = 0.35;
            cpy(e->title, sizeof(e->title), "Sloop John B"); cpy(e->artist, sizeof(e->artist), "The Beach Boys"); break;
    case 5: cpy(e->state, sizeof(e->state), "4.0"); e->has_min = e->has_max = e->has_step = true; e->min = 1; e->max = 10;
            e->step = 0.5; cpy(e->unit, sizeof(e->unit), "\xC2\xB0" "C"); break;
    case 6: cpy(e->state, sizeof(e->state), "2026-12-18T19:30:00+00:00"); break;
    default: cpy(e->state, sizeof(e->state), "locked"); break;
    }
}

void knob_home_demo_call(knob_home_ent_t *e, const knob_home_call_t *c)
{
    const char *end = c->data + strlen(c->data);
    double d = 0;
    bool has = false;
    jit_t it;
    const char *k, *v;
    size_t kl;
    if (jit_begin(&it, c->data, end, '{') && jobj_next(&it, &k, &kl, &v)) has = jnum(v, end, &d);
    const char *s = c->service;
    if (!strcmp(s, "toggle")) {
        cpy(e->state, sizeof(e->state), st(e, "on") ? "off" : "on");
    } else if (!strcmp(s, "turn_off")) {
        cpy(e->state, sizeof(e->state), "off");
    } else if (!strcmp(s, "turn_on")) {
        if (e->kind == KNOB_HOME_CLIMATE) cpy(e->state, sizeof(e->state), "heat");
        else if (e->kind != KNOB_HOME_SCENE) cpy(e->state, sizeof(e->state), "on");
        if (e->kind == KNOB_HOME_LIGHT && has) { e->has_level = true; e->level = round(d * 255.0 / 100.0); }
    } else if (!strcmp(s, "set_percentage") && has) {
        cpy(e->state, sizeof(e->state), "on");
        e->has_level = true;
        e->level = d;
    } else if (!strcmp(s, "set_cover_position") && has) {
        e->has_level = true;
        e->level = d;
        cpy(e->state, sizeof(e->state), d > 0 ? "open" : "closed");
    } else if (!strcmp(s, "open_cover")) {
        e->level = 100;
        cpy(e->state, sizeof(e->state), "open");
    } else if (!strcmp(s, "close_cover")) {
        e->level = 0;
        cpy(e->state, sizeof(e->state), "closed");
    } else if (!strcmp(s, "set_temperature") && has) {
        e->has_level = true;
        e->level = d;
    } else if (!strcmp(s, "volume_set") && has) {
        e->has_level = true;
        e->level = d;
    } else if (!strcmp(s, "media_play_pause")) {
        cpy(e->state, sizeof(e->state), st(e, "playing") ? "paused" : "playing");
    } else if (!strcmp(s, "set_value") && has) {
        snprintf(e->state, sizeof(e->state), "%.6g", d);
    } else if (!strcmp(s, "lock")) {
        cpy(e->state, sizeof(e->state), "locked");
    } else if (!strcmp(s, "unlock")) {
        cpy(e->state, sizeof(e->state), "unlocked");
    }
}
