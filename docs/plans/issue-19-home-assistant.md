# Plan: #19 Home Assistant mode

## Overview
A HOME mode on the ring that controls up to eight Home Assistant entities straight from the knob, over Home Assistant's
WebSocket API. No SignalK server, add-on or MQTT broker in between. Built 2026-12-18 on the owner's choice of the direct
WebSocket link ("option 3, full on") over MQTT.

## Relevant SPEC / ARCHITECTURE sections
- SPEC section 12 (modes), docs/ui-design.md section 3.9 (the screen), section 7 (LEDs), section 4 (stale handling).
- ARCHITECTURE: a new component `knob_ha` (the link), the entity logic in `knob_logic/knob_home.c`.

## Approach
- **Transport:** ESP-IDF's `esp_transport_ws` over TCP or TLS (the certificate bundle), already in the build: no new
  dependency. `.local` names resolve through lwIP's mDNS queries.
- **Protocol:** `auth_required`, then `auth` with a long-lived access token, `get_config` for the temperature unit,
  `subscribe_entities` with the configured entity ids (compact add, change and remove events), `call_service` for actions,
  `ping` every 20 s. Silent for 50 s: reconnect. Backoff 2 s doubling to 60 s, 5 minutes after a refused token.
- **Memory:** internal RAM is short (about 33 KB at the lowest). The link's task stack (8 KB) and its receive buffer (4 KB,
  growing to 64 KB, larger messages dropped) are in PSRAM. Messages are read with a small JSON scanner that allocates
  nothing (cJSON's small nodes would land in internal RAM). The settings live in their own struct, loaded once, so the
  settings struct that is copied onto stacks does not grow.
- **Entities:** the domain picks the page's kind: light, switch (also input_boolean, automation), fan, cover, climate,
  media_player, number (input_number, number), scene (also script, button, input_button), lock, sensor (also binary_sensor).
  `knob_home_view` turns an entity into what the screen shows. All of it is host tested.
- **Input:** turn adjusts the value on a page with one (brightness, fan speed, cover position, target temperature, volume,
  number), sent after a 400 ms pause, amber until Home Assistant shows it. Long press switches the turn to the pages and back
  (back on its own after 5 s). On a page without a value turn changes the page. Press runs the page's action (toggle, play
  and pause, run the scene); a lock asks for a confirm turn first. Double press opens the ring.
- **HOME without SignalK:** with HOME on screen and the link set up, the mode shows as soon as Wi-Fi is up, whatever the
  SignalK server does. Its own overlay covers Home Assistant: `NO LINK` or `TOKEN REFUSED`. A page whose entity is
  unavailable says so.
- **Not behind allow control:** that setting guards the boat's systems; Home Assistant has its own permissions on the token.
- **Demo mode:** eight simulated entities, actions change them locally, nothing is sent. HOME shows in demo mode only while
  `home_mode` is on.

## Settings
`knob.home_mode` (off by default), `ha_url` (`http://homeassistant.local:8123`, `https://...`, `ws://` or `wss://`),
`ha_token` (secret, never shown back), `ha_entities` (comma separated, up to eight), `ha_names` (optional short names in
the same order). All but `home_mode` apply after a restart.

## Test strategy
- Host tests: `test/host/test_knob_home.c` (kinds, ids, URLs, the subscribe events, the views, the calls, the demo).
- Renderer: `home-*` shots in tools/ui-render.
- Hardware checklist: against a real Home Assistant: connect, token refused, a light, a cover, climate, a lock, entity
  unavailable, Home Assistant restarted, Wi-Fi lost, internal RAM low water mark.

## Open questions
- None blocking. Later: more than eight entities, areas, a light's colour on the turn.

## Steps
- [x] knob_home logic and host tests
- [x] knob_ha link
- [x] settings, model, UI, LEDs, renderer
- [x] docs
- [ ] host tests and renderer shots (on the Pi)
- [ ] hardware checks against a real Home Assistant

## Files
components/knob_logic/knob_home.{h,c}, components/knob_ha/, components/knob_config/, components/knob_model/knob_model.c,
components/marine_ui/, components/knob_power/knob_power.c, tools/ui-render/ui_render.c, test/host/.
