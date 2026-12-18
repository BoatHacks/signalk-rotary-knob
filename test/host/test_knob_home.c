/* Host tests for components/knob_logic/knob_home.c (#19, Home Assistant mode). */
#include <math.h>
#include <string.h>

#include "knob_home.h"
#include "unity.h"

void setUp(void) {}
void tearDown(void) {}

static int apply(knob_home_ent_t *e, int n, const char *json) { return knob_home_apply(e, n, json, strlen(json)); }

static void test_kinds_and_ids(void)
{
    TEST_ASSERT_EQUAL_INT(KNOB_HOME_LIGHT, knob_home_kind("light.saloon"));
    TEST_ASSERT_EQUAL_INT(KNOB_HOME_SWITCH, knob_home_kind("input_boolean.anchor_light"));
    TEST_ASSERT_EQUAL_INT(KNOB_HOME_SWITCH, knob_home_kind("automation.night"));
    TEST_ASSERT_EQUAL_INT(KNOB_HOME_NUMBER, knob_home_kind("number.charge_limit"));
    TEST_ASSERT_EQUAL_INT(KNOB_HOME_SCENE, knob_home_kind("input_button.horn"));
    TEST_ASSERT_EQUAL_INT(KNOB_HOME_SENSOR, knob_home_kind("binary_sensor.bilge"));
    TEST_ASSERT_EQUAL_INT(KNOB_HOME_UNKNOWN, knob_home_kind("camera.mast"));
    TEST_ASSERT_EQUAL_INT(KNOB_HOME_UNKNOWN, knob_home_kind("lightsaloon"));
    TEST_ASSERT_TRUE(knob_home_id_ok("light.saloon_2"));
    TEST_ASSERT_FALSE(knob_home_id_ok("light."));
    TEST_ASSERT_FALSE(knob_home_id_ok("light.Saloon"));
    TEST_ASSERT_FALSE(knob_home_id_ok("light.sa loon"));
    TEST_ASSERT_FALSE(knob_home_id_ok("vacuum.robbie"));

    char ids[KNOB_HOME_MAX][KNOB_HOME_ID_MAX];
    int n = knob_home_split_ids(" light.saloon, bogus ,,fan.cabin ,camera.x,lock.door", ids, KNOB_HOME_MAX);
    TEST_ASSERT_EQUAL_INT(3, n);
    TEST_ASSERT_EQUAL_STRING("light.saloon", ids[0]);
    TEST_ASSERT_EQUAL_STRING("fan.cabin", ids[1]);
    TEST_ASSERT_EQUAL_STRING("lock.door", ids[2]);
    TEST_ASSERT_EQUAL_INT(0, knob_home_split_ids("", ids, KNOB_HOME_MAX));
    TEST_ASSERT_EQUAL_INT(2, knob_home_split_ids("light.a,light.b,light.c", ids, 2));
}

static void test_url(void)
{
    bool tls = true;
    char host[64];
    uint16_t port = 0;
    TEST_ASSERT_TRUE(knob_home_parse_url("http://homeassistant.local:8123", &tls, host, sizeof(host), &port));
    TEST_ASSERT_FALSE(tls);
    TEST_ASSERT_EQUAL_STRING("homeassistant.local", host);
    TEST_ASSERT_EQUAL_UINT16(8123, port);
    TEST_ASSERT_TRUE(knob_home_parse_url("https://ha.example.org/", &tls, host, sizeof(host), &port));
    TEST_ASSERT_TRUE(tls);
    TEST_ASSERT_EQUAL_UINT16(443, port);
    TEST_ASSERT_TRUE(knob_home_parse_url("ws://10.1.2.3/api/websocket", &tls, host, sizeof(host), &port));
    TEST_ASSERT_EQUAL_STRING("10.1.2.3", host);
    TEST_ASSERT_EQUAL_UINT16(80, port);
    TEST_ASSERT_TRUE(knob_home_parse_url("wss://[fd00::5]:8443", &tls, host, sizeof(host), &port));
    TEST_ASSERT_EQUAL_STRING("fd00::5", host);
    TEST_ASSERT_EQUAL_UINT16(8443, port);
    TEST_ASSERT_FALSE(knob_home_parse_url("homeassistant.local:8123", &tls, host, sizeof(host), &port));
    TEST_ASSERT_FALSE(knob_home_parse_url("http://", &tls, host, sizeof(host), &port));
    TEST_ASSERT_FALSE(knob_home_parse_url("http://ha:99999", &tls, host, sizeof(host), &port));
    TEST_ASSERT_FALSE(knob_home_parse_url("http://ha:x", &tls, host, sizeof(host), &port));
    TEST_ASSERT_FALSE(knob_home_parse_url("", &tls, host, sizeof(host), &port));
}

static void test_apply_add_change_remove(void)
{
    knob_home_ent_t e[2];
    knob_home_ent_init(&e[0], "light.saloon");
    knob_home_ent_init(&e[1], "sensor.water");
    const char *add =
        "{\"id\":1,\"type\":\"event\",\"event\":{\"a\":{"
        "\"light.saloon\":{\"s\":\"on\",\"a\":{\"friendly_name\":\"Salon K\\u00fcche \\\"Main\\\"\",\"brightness\":128,"
        "\"rgb_color\":[255,200,100],\"supported_color_modes\":[\"brightness\"],\"supported_features\":40,"
        "\"nested\":{\"brightness\":3,\"x\":[1,{\"y\":\"}\"}]}},\"c\":\"01H\",\"lc\":1700000000.1},"
        "\"light.other\":{\"s\":\"off\",\"a\":{}},"
        "\"sensor.water\":{\"s\":\"62.5\",\"a\":{\"unit_of_measurement\":\"%\",\"friendly_name\":\"Water tank\"}}}}}";
    TEST_ASSERT_EQUAL_INT(2, apply(e, 2, add));
    TEST_ASSERT_TRUE(e[0].known);
    TEST_ASSERT_EQUAL_STRING("on", e[0].state);
    TEST_ASSERT_EQUAL_STRING("Salon Kueche \"Main\"", e[0].name);
    TEST_ASSERT_TRUE(e[0].has_level);
    TEST_ASSERT_EQUAL_DOUBLE(128, e[0].level);
    TEST_ASSERT_TRUE(e[0].has_rgb);
    TEST_ASSERT_EQUAL_HEX32(0xFFC864, e[0].rgb);
    TEST_ASSERT_TRUE(e[0].dimmable);
    TEST_ASSERT_EQUAL_UINT32(40, e[0].features);
    TEST_ASSERT_EQUAL_STRING("%", e[1].unit);

    /* changes: off with the brightness removed, as Home Assistant sends it */
    const char *off = "{\"id\":1,\"type\":\"event\",\"event\":{\"c\":{\"light.saloon\":{\"+\":{\"s\":\"off\",\"lc\":1.0,"
                      "\"a\":{\"rgb_color\":null}},\"-\":{\"a\":[\"brightness\"]}}}}}";
    TEST_ASSERT_EQUAL_INT(1, apply(e, 2, off));
    TEST_ASSERT_EQUAL_STRING("off", e[0].state);
    TEST_ASSERT_FALSE(e[0].has_level);
    TEST_ASSERT_FALSE(e[0].has_rgb);
    TEST_ASSERT_TRUE(e[0].dimmable);   /* the colour modes stay */
    TEST_ASSERT_EQUAL_STRING("Salon Kueche \"Main\"", e[0].name);

    /* an attribute change alone keeps the state */
    TEST_ASSERT_EQUAL_INT(1, apply(e, 2, "{\"c\":{\"sensor.water\":{\"+\":{\"a\":{\"friendly_name\":\"Tank\"}}}}}"));
    TEST_ASSERT_EQUAL_STRING("62.5", e[1].state);
    TEST_ASSERT_EQUAL_STRING("Tank", e[1].name);

    /* removal */
    TEST_ASSERT_EQUAL_INT(1, apply(e, 2, "{\"r\":[\"sensor.water\",\"light.nothere\"]}"));
    TEST_ASSERT_FALSE(e[1].known);
    TEST_ASSERT_EQUAL_STRING("sensor.water", e[1].id);
    TEST_ASSERT_EQUAL_STRING("", e[1].state);

    /* not a subscription message, or broken */
    TEST_ASSERT_EQUAL_INT(-1, apply(e, 2, "{\"id\":2,\"type\":\"result\",\"success\":true,\"result\":null}"));
    TEST_ASSERT_EQUAL_INT(-1, apply(e, 2, "[1,2]"));
    TEST_ASSERT_EQUAL_INT(-1, apply(e, 2, "{\"a\":{\"light.saloon\":{\"s\":\"on\"}"));   /* cut off: nothing applied */
}

static void test_messages(void)
{
    char t[24], u[8];
    int id = -1;
    const char *ok = "{\"id\":7,\"type\":\"result\",\"success\":true,\"result\":{\"unit_system\":{\"length\":\"km\","
                     "\"temperature\":\"\\u00b0C\"}}}";
    TEST_ASSERT_TRUE(knob_home_msg_type(ok, strlen(ok), t, sizeof(t), &id));
    TEST_ASSERT_EQUAL_STRING("result", t);
    TEST_ASSERT_EQUAL_INT(7, id);
    TEST_ASSERT_TRUE(knob_home_msg_success(ok, strlen(ok)));
    TEST_ASSERT_TRUE(knob_home_config_temp_unit(ok, strlen(ok), u, sizeof(u)));
    TEST_ASSERT_EQUAL_STRING("\xC2\xB0" "C", u);
    const char *auth = "{\"type\":\"auth_required\",\"ha_version\":\"2026.12.1\"}";
    TEST_ASSERT_TRUE(knob_home_msg_type(auth, strlen(auth), t, sizeof(t), &id));
    TEST_ASSERT_EQUAL_STRING("auth_required", t);
    TEST_ASSERT_EQUAL_INT(0, id);
    const char *bad = "{\"id\":9,\"type\":\"result\",\"success\":false,\"error\":{\"code\":\"not_found\"}}";
    TEST_ASSERT_FALSE(knob_home_msg_success(bad, strlen(bad)));

    char ids[2][KNOB_HOME_ID_MAX] = { "light.a", "lock.b" };
    char out[160];
    TEST_ASSERT_TRUE(knob_home_subscribe_json(ids, 2, 3, out, sizeof(out)) > 0);
    TEST_ASSERT_EQUAL_STRING("{\"id\":3,\"type\":\"subscribe_entities\",\"entity_ids\":[\"light.a\",\"lock.b\"]}", out);
    TEST_ASSERT_EQUAL_UINT(0, knob_home_subscribe_json(ids, 2, 3, out, 20));
    knob_home_call_t c = { "light", "turn_on", "{\"brightness_pct\":40}" };
    TEST_ASSERT_TRUE(knob_home_call_json(&c, "light.a", 12, out, sizeof(out)) > 0);
    TEST_ASSERT_EQUAL_STRING("{\"id\":12,\"type\":\"call_service\",\"domain\":\"light\",\"service\":\"turn_on\","
                             "\"service_data\":{\"brightness_pct\":40},\"target\":{\"entity_id\":\"light.a\"}}", out);
}

static knob_home_ent_t ent(const char *id, const char *json_a)
{
    knob_home_ent_t e;
    knob_home_ent_init(&e, id);
    char buf[512];
    snprintf(buf, sizeof(buf), "{\"a\":{\"%s\":%s}}", id, json_a);
    TEST_ASSERT_EQUAL_INT(1, knob_home_apply(&e, 1, buf, strlen(buf)));
    return e;
}

static void test_light(void)
{
    knob_home_ent_t e = ent("light.saloon", "{\"s\":\"on\",\"a\":{\"brightness\":166,\"supported_color_modes\":[\"hs\"]}}");
    double v;
    TEST_ASSERT_TRUE(knob_home_adjustable(&e));
    TEST_ASSERT_TRUE(knob_home_value(&e, &v));
    TEST_ASSERT_EQUAL_DOUBLE(65, v);
    TEST_ASSERT_EQUAL_DOUBLE(70, knob_home_adjust(&e, v, 1));
    TEST_ASSERT_EQUAL_DOUBLE(100, knob_home_adjust(&e, 95, 4));
    TEST_ASSERT_EQUAL_DOUBLE(0, knob_home_adjust(&e, 5, -3));
    knob_home_call_t c;
    TEST_ASSERT_TRUE(knob_home_call_set(&e, 40, &c));
    TEST_ASSERT_EQUAL_STRING("light", c.domain);
    TEST_ASSERT_EQUAL_STRING("turn_on", c.service);
    TEST_ASSERT_EQUAL_STRING("{\"brightness_pct\":40}", c.data);
    TEST_ASSERT_TRUE(knob_home_call_set(&e, 0, &c));
    TEST_ASSERT_EQUAL_STRING("turn_off", c.service);
    TEST_ASSERT_TRUE(knob_home_call_press(&e, &c));
    TEST_ASSERT_EQUAL_STRING("toggle", c.service);

    /* an on/off light: no turn, ON / OFF */
    knob_home_ent_t r = ent("light.deck", "{\"s\":\"off\",\"a\":{\"supported_color_modes\":[\"onoff\"]}}");
    TEST_ASSERT_FALSE(knob_home_adjustable(&r));
    knob_home_view_t vw;
    knob_home_view(&r, "", "", &vw);
    TEST_ASSERT_EQUAL_STRING("OFF", vw.value);
    TEST_ASSERT_EQUAL_STRING("DECK", vw.name);
    TEST_ASSERT_EQUAL_STRING("PRESS: ON", vw.line);
    TEST_ASSERT_FALSE(vw.has_value);

    /* a dimmable light that is off: 0 %, the turn switches it on */
    knob_home_ent_t o = ent("light.saloon", "{\"s\":\"off\",\"a\":{\"brightness\":null,\"supported_color_modes\":[\"brightness\"]}}");
    TEST_ASSERT_TRUE(knob_home_value(&o, &v));
    TEST_ASSERT_EQUAL_DOUBLE(0, v);
    knob_home_view(&o, "Main light", "", &vw);
    TEST_ASSERT_EQUAL_STRING("MAIN LIGHT", vw.name);
    TEST_ASSERT_EQUAL_STRING("OFF", vw.value);
    TEST_ASSERT_TRUE(vw.has_value);
    TEST_ASSERT_EQUAL_DOUBLE(0, vw.v);

    /* a very low brightness is 1 %, not off */
    knob_home_ent_t low = ent("light.x", "{\"s\":\"on\",\"a\":{\"brightness\":1,\"supported_color_modes\":[\"brightness\"]}}");
    TEST_ASSERT_TRUE(knob_home_value(&low, &v));
    TEST_ASSERT_EQUAL_DOUBLE(1, v);
}

static void test_fan_cover(void)
{
    knob_home_ent_t f = ent("fan.cabin", "{\"s\":\"on\",\"a\":{\"percentage\":33,\"percentage_step\":33.333333333,"
                                         "\"supported_features\":1}}");
    TEST_ASSERT_TRUE(knob_home_adjustable(&f));
    double v = knob_home_adjust(&f, 33, 1);
    TEST_ASSERT_DOUBLE_WITHIN(0.01, 66.67, v);
    knob_home_call_t c;
    TEST_ASSERT_TRUE(knob_home_call_set(&f, v, &c));
    TEST_ASSERT_EQUAL_STRING("set_percentage", c.service);
    TEST_ASSERT_EQUAL_STRING("{\"percentage\":67}", c.data);
    TEST_ASSERT_DOUBLE_WITHIN(0.01, 0, knob_home_adjust(&f, 33, -1));

    knob_home_ent_t cv = ent("cover.hatch", "{\"s\":\"closing\",\"a\":{\"current_position\":30,\"supported_features\":15}}");
    TEST_ASSERT_TRUE(knob_home_adjustable(&cv));
    TEST_ASSERT_TRUE(knob_home_call_press(&cv, &c));
    TEST_ASSERT_EQUAL_STRING("stop_cover", c.service);
    knob_home_ent_t cc = ent("cover.hatch", "{\"s\":\"closed\",\"a\":{\"supported_features\":3}}");
    TEST_ASSERT_FALSE(knob_home_adjustable(&cc));
    TEST_ASSERT_TRUE(knob_home_call_press(&cc, &c));
    TEST_ASSERT_EQUAL_STRING("open_cover", c.service);
    knob_home_view_t vw;
    knob_home_view(&cc, "", "", &vw);
    TEST_ASSERT_EQUAL_STRING("CLOSED", vw.value);
    TEST_ASSERT_FALSE(vw.on);
    knob_home_ent_t co = ent("cover.hatch", "{\"s\":\"open\",\"a\":{\"supported_features\":3}}");
    TEST_ASSERT_TRUE(knob_home_call_press(&co, &c));
    TEST_ASSERT_EQUAL_STRING("close_cover", c.service);
}

static void test_climate_media_number(void)
{
    knob_home_ent_t h = ent("climate.heater", "{\"s\":\"heat\",\"a\":{\"temperature\":20.5,\"current_temperature\":18.4,"
                                              "\"min_temp\":7,\"max_temp\":30,\"target_temp_step\":0.5,"
                                              "\"hvac_action\":\"heating\",\"supported_features\":385}}");
    TEST_ASSERT_TRUE(knob_home_adjustable(&h));
    TEST_ASSERT_EQUAL_DOUBLE(21.0, knob_home_adjust(&h, 20.5, 1));
    TEST_ASSERT_EQUAL_DOUBLE(30.0, knob_home_adjust(&h, 29.5, 5));
    knob_home_call_t c;
    TEST_ASSERT_TRUE(knob_home_call_set(&h, 21, &c));
    TEST_ASSERT_EQUAL_STRING("{\"temperature\":21.0}", c.data);
    TEST_ASSERT_TRUE(knob_home_call_press(&h, &c));
    TEST_ASSERT_EQUAL_STRING("turn_off", c.service);
    knob_home_view_t vw;
    knob_home_view(&h, "", "\xC2\xB0" "C", &vw);
    TEST_ASSERT_EQUAL_STRING("20.5", vw.value);
    TEST_ASSERT_EQUAL_STRING("\xC2\xB0" "C", vw.unit);
    TEST_ASSERT_EQUAL_STRING("HEAT \xE2\x80\xA2 NOW 18.4\xC2\xB0", vw.line);
    TEST_ASSERT_EQUAL_INT(1, vw.decimals);

    knob_home_ent_t m = ent("media_player.stereo", "{\"s\":\"playing\",\"a\":{\"volume_level\":0.35,\"media_title\":\"Sj\\u00f6manss\\u00e5ng\","
                                                   "\"supported_features\":152461}}");
    TEST_ASSERT_TRUE(knob_home_adjustable(&m));
    TEST_ASSERT_TRUE(knob_home_call_set(&m, 37, &c));
    TEST_ASSERT_EQUAL_STRING("volume_set", c.service);
    TEST_ASSERT_EQUAL_STRING("{\"volume_level\":0.37}", c.data);
    TEST_ASSERT_TRUE(knob_home_call_press(&m, &c));
    TEST_ASSERT_EQUAL_STRING("media_play_pause", c.service);
    knob_home_view(&m, "", "", &vw);
    TEST_ASSERT_EQUAL_STRING("35%", vw.value);
    TEST_ASSERT_EQUAL_STRING("Sjoemanssaang", vw.line);
    TEST_ASSERT_TRUE(vw.on);

    knob_home_ent_t n = ent("input_number.fridge", "{\"s\":\"4.0\",\"a\":{\"min\":1,\"max\":10,\"step\":0.5,"
                                                   "\"unit_of_measurement\":\"\\u00b0C\"}}");
    TEST_ASSERT_TRUE(knob_home_adjustable(&n));
    TEST_ASSERT_EQUAL_DOUBLE(3.0, knob_home_adjust(&n, 4.0, -2));
    TEST_ASSERT_EQUAL_DOUBLE(1.0, knob_home_adjust(&n, 1.5, -5));
    TEST_ASSERT_TRUE(knob_home_call_set(&n, 3.5, &c));
    TEST_ASSERT_EQUAL_STRING("input_number", c.domain);
    TEST_ASSERT_EQUAL_STRING("{\"value\":3.5}", c.data);
    TEST_ASSERT_FALSE(knob_home_call_press(&n, &c));
    knob_home_view(&n, "", "", &vw);
    TEST_ASSERT_EQUAL_STRING("4.0", vw.value);
    TEST_ASSERT_EQUAL_STRING("1.0 .. 10.0", vw.line);
}

static void test_scene_lock_sensor_unavailable(void)
{
    knob_home_call_t c;
    knob_home_ent_t s = ent("scene.evening", "{\"s\":\"2026-12-18T19:30:00+00:00\",\"a\":{}}");
    TEST_ASSERT_FALSE(knob_home_adjustable(&s));
    TEST_ASSERT_TRUE(knob_home_call_press(&s, &c));
    TEST_ASSERT_EQUAL_STRING("scene", c.domain);
    TEST_ASSERT_EQUAL_STRING("turn_on", c.service);
    knob_home_ent_t b = ent("input_button.horn", "{\"s\":\"unknown\",\"a\":{}}");
    TEST_ASSERT_TRUE(knob_home_call_press(&b, &c));
    TEST_ASSERT_EQUAL_STRING("press", c.service);

    knob_home_ent_t l = ent("lock.companionway", "{\"s\":\"locked\",\"a\":{}}");
    TEST_ASSERT_TRUE(knob_home_press_confirms(&l));
    TEST_ASSERT_TRUE(knob_home_call_press(&l, &c));
    TEST_ASSERT_EQUAL_STRING("unlock", c.service);
    knob_home_view_t vw;
    knob_home_view(&l, "", "", &vw);
    TEST_ASSERT_EQUAL_STRING("LOCKED", vw.value);
    TEST_ASSERT_EQUAL_STRING("UNLOCK", vw.confirm);
    TEST_ASSERT_TRUE(vw.confirms);

    knob_home_ent_t t = ent("sensor.water", "{\"s\":\"62.4567\",\"a\":{\"unit_of_measurement\":\"%\"}}");
    knob_home_view(&t, "", "", &vw);
    TEST_ASSERT_EQUAL_STRING("62.5", vw.value);
    TEST_ASSERT_EQUAL_STRING("%", vw.unit);
    TEST_ASSERT_FALSE(vw.press_acts);
    knob_home_ent_t bs = ent("binary_sensor.bilge_pump", "{\"s\":\"on\",\"a\":{}}");
    knob_home_view(&bs, "", "", &vw);
    TEST_ASSERT_EQUAL_STRING("ON", vw.value);
    TEST_ASSERT_EQUAL_STRING("BILGE PUMP", vw.name);

    knob_home_ent_t u = ent("light.saloon", "{\"s\":\"unavailable\",\"a\":{\"friendly_name\":\"Saloon\"}}");
    TEST_ASSERT_TRUE(knob_home_unavailable(&u));
    TEST_ASSERT_FALSE(knob_home_call_press(&u, &c));
    knob_home_view(&u, "", "", &vw);
    TEST_ASSERT_FALSE(vw.available);
    TEST_ASSERT_EQUAL_STRING("---", vw.value);
    TEST_ASSERT_EQUAL_STRING("UNAVAILABLE", vw.line);

    knob_home_ent_t w;
    knob_home_ent_init(&w, "light.saloon");
    knob_home_view(&w, "", "", &vw);
    TEST_ASSERT_FALSE(vw.known);
    TEST_ASSERT_EQUAL_STRING("WAITING", vw.line);
}

static void test_demo(void)
{
    knob_home_ent_t e;
    knob_home_view_t vw;
    knob_home_call_t c;
    for (int i = 0; i < KNOB_HOME_DEMO_COUNT; i++) {
        knob_home_demo(&e, i);
        knob_home_view(&e, "", "\xC2\xB0" "C", &vw);
        TEST_ASSERT_TRUE(vw.known);
        TEST_ASSERT_TRUE(vw.available);
        TEST_ASSERT_TRUE(strlen(vw.name) > 0);
    }
    knob_home_demo(&e, 0);
    TEST_ASSERT_TRUE(knob_home_call_set(&e, 30, &c));
    knob_home_demo_call(&e, &c);
    double v;
    TEST_ASSERT_TRUE(knob_home_value(&e, &v));
    TEST_ASSERT_EQUAL_DOUBLE(30, v);
    TEST_ASSERT_TRUE(knob_home_call_press(&e, &c));
    knob_home_demo_call(&e, &c);
    TEST_ASSERT_EQUAL_STRING("off", e.state);
    knob_home_demo(&e, 7);
    TEST_ASSERT_TRUE(knob_home_call_press(&e, &c));
    knob_home_demo_call(&e, &c);
    TEST_ASSERT_EQUAL_STRING("unlocked", e.state);
    knob_home_demo(&e, 5);
    TEST_ASSERT_TRUE(knob_home_call_set(&e, 5.5, &c));
    knob_home_demo_call(&e, &c);
    TEST_ASSERT_EQUAL_STRING("5.5", e.state);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_kinds_and_ids);
    RUN_TEST(test_url);
    RUN_TEST(test_apply_add_change_remove);
    RUN_TEST(test_messages);
    RUN_TEST(test_light);
    RUN_TEST(test_fan_cover);
    RUN_TEST(test_climate_media_number);
    RUN_TEST(test_scene_lock_sensor_unavailable);
    RUN_TEST(test_demo);
    return UNITY_END();
}
