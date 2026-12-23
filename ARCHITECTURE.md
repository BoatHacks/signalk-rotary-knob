# SignalK Rotary Knob Architecture

> DRAFT 1. Requirements live in [SPEC.md](SPEC.md), the screens and input rules in [docs/ui-design.md](docs/ui-design.md), the board
> in [docs/hardware.md](docs/hardware.md), the evidence behind the base choice in [docs/history/spike-espos.md](docs/history/spike-espos.md).
> Items marked **(verify)** are unchecked against a live server or the board.

## 1. Overview

One firmware image for the Elecrow CrowPanel 1.28" (ESP32-S3), built on **espOS** (Wi-Fi setup, NVS config, SignalK client,
web settings page) with our own knob application on top: board drivers, LVGL UI, a state model fed by SignalK, adapters that turn UI
actions into SignalK calls, and a USB composite device (CDC log + HID).

```
                    +-------------------- SignalK server (boat LAN) --------------------+
                    |  WS delta stream      REST v2 (autopilot, notifications)   plugin |
                    +--------^----------------------------^-----------------------------+
                             | espos_sk (WS, token)       | espos_sk_http (token)
   +-------------------------+----------------------------+---------------------------+
   |  ESP32-S3                                                                         |
   |                                                                                   |
   |   espOS: wifi/net, config (NVS), httpd + settings UI, event bus, health           |
   |      |                                                                            |
   |   knob_model  <---- SignalK subscriptions (stream task callbacks, copy + enqueue) |
   |      | owns marine_ui_snapshot_t, stale timeouts, connection -> system screen     |
   |      |  snapshot (every change, max 10 Hz)            ^ actions                   |
   |      v                                                |                           |
   |   marine_ui (LVGL 9.3) <--- input task (encoder, button, touch) via feed_*        |
   |      | action callback -> queue                                                   |
   |      v                                                                            |
   |   knob_actions (worker task) --> adapters: autopilot | anchor | dimmer | notify   |
   |                              \--> knob_hid (HID reports)   knob_power (dim, LEDs)  |
   |                                                                                   |
   |   board: display, backlight, PCNT encoder, button, CST816D, WS2812, rails         |
   |   knob_usb: TinyUSB composite (CDC logs + HID), 1200 baud -> ROM download         |
   +-----------------------------------------------------------------------------------+
```

Principles:
- **The UI never talks to the network and the network code never touches LVGL.** The model owns the snapshot, adapters own all
  SignalK API details. The seam between them is the `marine_ui_snapshot_t` / `marine_ui_action_t` pair that already exists in
  `ui/marine_ui_v5`.
- **Fail safe.** Losing the link, the server, or the knob never changes autopilot or anchor state (SPEC section 2). No action is
  sent while its inputs are stale, and nothing non-idempotent is retried.
- **espOS owns the plumbing, we own the product.** We do not fork espOS. Where it lacks something (display, encoder, HID,
  dimming) the code is ours, in separate components.

## 2. System Components

All new components live under `components/`. Public headers are the only coupling between them.

### 2.1 board
Pin map, power rails (GPIO1/2 high first), GC9A01 over SPI2, backlight PWM, PCNT quadrature (x4, 4 edges per detent), button,
CST816D (reset pulse, ghost-report filter, centre dead zone), WS2812 on GPIO48 via RMT. Promoted from `spike/main/board.c`.
Owns nothing above hardware: it returns steps, edges and touch points. Depends on esp_lcd, esp_driver_*.

### 2.2 lv_port
LVGL 9.3 port from the spike: two 19.2 KB DMA draw buffers, partial render, async flush, recursive mutex, the LVGL task, PSRAM
for allocations over 4 KB. Provides `lv_port_lock()/unlock()`. No encoder indev: `marine_ui` has its own semantic classifier
(single, double, long) and takes raw steps and button edges, so the LVGL group/indev path from the spike is dropped.

### 2.3 marine_ui
The UI package in `ui/marine_ui_v5`, moved here unchanged as a component. Draws every mode, system screen, the mode ring, alarm
screen and stale overlay, from a snapshot. Emits `marine_ui_action_t` through one callback. Not compiled on hardware yet, so
bring-up is a risk item (section 9).

### 2.4 input
One task, 5 ms period: reads `board` for encoder steps, button level and touch, debounces the button, then calls
`marine_ui_feed_encoder_step()`, `feed_button_edge()`, `feed_touch()` under the LVGL lock and stamps `knob_power`'s activity
time. Activity is tracked here, **not** through LVGL's inactivity counter, so the dimmer wakes on turn, push and touch alike
(closes SPEC question 7). The input task also applies the 5 s boot hold for reset-setup.

### 2.4a knob_net
Polls espOS (Wi-Fi state machine, SignalK token state, stream status) every 250 ms and reports one boot phase: starting,
setup portal, Wi-Fi, server search, pairing, token check, link, failed, online. It carries a short text for the splash
status bar and a progress value for the progress bar. Polled, not event driven, so it cannot interfere with espOS. The model
maps the phase to a system screen: setup portal, pairing and failed have their own screens. The splash shows the other phases
until the token is verified for the first time since boot, then the mode screen opens (`CONNECTING` until the first data) and
stays, with `LINK LOST` after a later drop (rule in `knob_logic`, `knob_boot_show_mode`).

### 2.5 knob_model
The only owner of `marine_ui_snapshot_t`. Inputs, all copied and enqueued from callbacks (never blocking on the stream task):
- SignalK subscriptions (`espos_sk_subscribe`), values and `meta` (for `meta.timeout`).
- Poll results from the adapters (autopilot `GET`, anchor state if not on the stream).
- espOS events (network up, token pending/approved/denied, stream connected/lost) mapped to `marine_system_screen_t`
  (BOOT, WIFI_PORTAL, CONNECTING with `connect_step`, PAIRING, CANNOT_CONNECT, OPERATIONAL).
- `knob_usb` (host enumerated), `knob_power` (night palette from `environment.mode`).

It stamps `<name>_updated_ms` with the knob's clock at arrival and fills `<name>_timeout_ms` from `meta.timeout` or the
per-path default in config. Staleness stays the UI's job (it computes age from the pair). Pushes a snapshot to `marine_ui`
under the LVGL lock when something changed, at most 10 Hz, plus a 1 s heartbeat so ages advance. Decided deviation from SPEC 6.1:
age is measured from the knob's receive time, not the server's timestamp, because the knob has no trusted clock before NTP.
A value the server held for a while shows fresh when it arrives. Revisit if a boat's deltas lag in bursts (section 9).

### 2.6 knob_actions and adapters
`marine_ui` calls a single callback that does nothing but push the action on a queue (never blocks the LVGL task). The
**actions task** pops it and dispatches to the adapter for the action's domain. Adapters are the only code that knows SignalK
paths and endpoints, and they use `espos_sk_put()` for stream PUTs and `espos_sk_http_*` for REST (authenticated with the
espOS token, blocking, so on this task only):

| Adapter | Does |
|---|---|
| autopilot | v2 API: `engage`, `disengage`, `PUT target` (radians), status `GET` for state/mode/target. Device id from config, default `_default`. |
| anchor | Drives `hoekens-anchor-alarm` (decided 2026-11-23, installed on the boat): REST `POST /plugins/hoekens-anchor-alarm/dropAnchor` (arm, position from the knob's `navigation.position` subscription plus a circle zone), `setZone` (radius or move the drop point), `raiseAnchor` (disarm). Uses `espos_sk_http` with the knob's readwrite token. Ack through the Notifications API (to verify). Another plugin means another adapter. |
| dimmer | `espos_sk_put()` on the configured channel path. Each channel has a value form chosen on the settings page: ratio 0..1, percent 0..100, or on/off. The boat's real convention is checked on the bench (SPEC question 2). |
| notifications | Acknowledge via the server Notifications API, falls back to the plugin if the anchor alarm does not use it (**verify**). |

Rules every adapter follows: refuse when the knob is not ONLINE or the inputs it depends on are stale (answer with a UI error
instead), never retry `engage`, `disengage`, `arm` or `disarm`, report success or failure to the model so the UI shows the real
server state rather than assuming. `SET_CTS` is absolute (idempotent); relative adjusts are made in the UI from the current
target.

### 2.7 knob_power
Backlight level (`ACTIVE` 60 %, `DIM` 10 % defaults, configurable), idle timer from the input task's activity stamp, overrides
(never fully off while the autopilot is engaged or an alarm is active, alarm wakes the screen), day/night level from
`environment.mode`. Executes `MARINE_ACT_POWER_SET_BACKLIGHT` from the UI: 100 means the active brightness
(`knob.brightness_pct`), lower values the dim level, which never exceeds it. Also owns the LED patterns
(`MARINE_ACT_ALARM_LED_PULSE` / `_SLOW_PULSE`, state colours, turn feedback, off in night mode) on a small timer task, and the
global LED switch (`knob.leds_on`): off keeps every LED dark, the alarm patterns included.

### 2.8 knob_usb and knob_hid
TinyUSB composite (esp_tinyusb 2.x): CDC for logs and one HID interface with three reports (keyboard, mouse, consumer control).
`knob_hid` turns `MARINE_ACT_HID_TURN/PRESS/NEXT_PROFILE` into reports for the selected profile: chartplotter (mouse wheel and
left button), media (volume up and down, push is mute), navigation keys (left and right arrows, push is Enter). Reports go through a
small queue and task, only while a host has enumerated the knob. Written 2026-11-23, compiled, **not tested against a host yet**. Wi-Fi and the model keep running in HID mode so alarms
still reach screen and LEDs. `usb_host_enumerated` feeds the snapshot, and the HID entry in the mode ring appears only while a
host has enumerated the knob. The 1200 baud open on the CDC port reboots into the ROM download mode for reflashing
(verified in the spike).

### 2.9 knob_config
Config schema in espOS's NVS config store, exposed on the espOS settings page: visible modes, autopilot id, dimmer channels
(name plus path, up to 6), anchor plugin target, steps, timeouts and per-path stale defaults, dim levels, HID profile, and
the SignalK server host override, and `allow_control`. Versioned schema with defaults, so a firmware update never fails on old
NVS. Export and import are espOS's `GET` and `PUT /api/v1/config` (SPEC section 6.2a). Every key but the light channels applies at
once (live reload, section 2.9a).

### 2.9a knob_api
The knob's own REST endpoints on the espOS httpd (SPEC section 6.2a): `GET`/`PUT /api/v1/knob/mode` and
`GET /api/v1/knob/status`. Registered after `espos_start()`, protected like every espOS handler. The body checks are in
`knob_logic` (`knob_mode_request`), the mode switch goes through `knob_model_set_mode()`, which opens the mode under the LVGL lock
and stores it like a ring change.

Live reload: `knob_config_watch()` subscribes to the knob namespace. The callback runs on espOS's httpd task (internal RAM stack,
so it may read the settings store) and copies the changed settings into the model under its spinlock. The autopilot id reaches
the actions task through a hook that copies it, so a change never tears a request. The light channels are left as loaded at
boot. When `allow_control` goes on, the model counts it in the snapshot (`control_on_seq`) and marine_ui shows `CONTROL ON`.

### 2.9b Settings screen (#5)
marine_ui's settings mode shows the list from `knob_logic` (items, value steps, confirm turn) and the values from the snapshot
(`setting[]`, filled by knob_model only while the screen is open, plus the read-only info). A change goes out as
`MARINE_ACT_SETTING_SET`. The action arrives on the input task, whose stack is in PSRAM, so knob_model hands the write to the
LVGL task with `lv_async_call`. The write reaches `knob_config_watch` like a change from the web page, and the model applies it
(backlight, LEDs, HID profile, night mode, dim times) after releasing its own mutex. Writes from the knob are flagged, so allow
control switched on at the knob shows no CONTROL ON notice. `MARINE_ACT_SETUP_AP` calls `espos_wifi_portal_open(true)` and the
model gives the access point back to espOS's policy after 10 minutes. Reset setup (`MARINE_ACT_SYS_FACTORY_RESET`, also from
the boot hold) clears `wifi.ssid0..3`, forgets the SignalK token and restarts, on the LVGL task. The HID profile is stored too
(`knob.hid_profile`), the HID long press writes it the same way.

### 2.9d Music (#6)
knob_model subscribes to the jukebox paths (SPEC section 6.3), keeps the master volume, playback state, track and up to four
zones (found from `entertainment.jukebox.zones.<id>.*`, parsed by `knob_jukebox_zone_path`), and fills the snapshot's volume
targets. knob_actions sends the volume as a SignalK `PUT` of the ratio, the controls as `PUT` 1 then 0 after 300 ms, and fetches
the zone names over REST on its poll while a zone has none (at most every 30 s). The UI holds a turned volume for 0.4 s before
it sends it and shows it amber until the server's value matches, like the autopilot target. The mode number is appended
(stored last mode), its ring position comes from the ring's own order.

### 2.9e Motor (#8)
The safety rules are one pure state machine, `knob_motor` in knob_logic (host tested): arming (only at neutral, with allow
control, a fresh gear and no fault, then a confirm turn), the speed-dependent steps, the stop on neutral (a turn ends there, the next one goes on),
long press for neutral and for disarm, the soft limits and their double-press override, and the fall back to neutral on control
off, link loss, a gear older than 3 s, a fault, a gear that does not follow, or idle. It also decides what goes out: a change,
one 0 on a disarm, and a 1 s keepalive, never anything after a reboot.

knob_model owns the state machine under its spinlock. The UI sends each click and press as an action at once; knob_model feeds
it on the input task, where the clicks are timed, and wakes the model task, which ticks it every loop (100 ms, or sooner) and
sends the throttle with `espos_sk_put` over the stream. The throttle never waits in knob_actions' HTTP queue, so a neutral
leaves within a few milliseconds. The motor's paths are built from `knob.motor_id` at subscribe time (a change needs a restart).
The motor's inputs skip the UI's stale gate: knob_motor itself refuses or falls back to neutral, and a long press for neutral is
never swallowed. In demo mode a simulated motor follows the knob and nothing is sent. knob_power draws the throttle on the rim
and flashes amber for the limit warning. The mode number is appended (6), the ring puts it just before AUTO (ring order in marine_ui, ui-design section 2).

### 2.9c Demo mode (#4)
Chosen at boot from `knob.demo`; changing the key restarts the knob. In demo mode knob_model stops espOS's SignalK client right
after `espos_start()` (before Wi-Fi is up), locks knob_actions (every action bound for SignalK is dropped, the autopilot poll
stops, USB-HID still works) and feeds its model state from the simulation in knob_logic (`knob_demo.c`, host tested): the same
`s_m` fields SignalK would fill, so the snapshot is built the same way. The UI's actions are applied to the simulation, anchor
actions report OK. The snapshot carries `demo` for the tag, the status API reports it. The LEDs show nothing extra (owner, 2026-11-24).

### 2.10 main
`app_main` order, chosen for time to first pixels:
1. `board_power_on()`, `board_display_init()`, backlight at the dim level, boot screen via the raw path.
2. `board_input_init()`, `lv_port_init()`, `marine_ui_init()` with `BOOT` snapshot.
3. `knob_usb`, `knob_power`, `knob_config`.
4. `espos_start()`, then `knob_model` and `knob_actions` once the espOS events can be received.
Spike measurements: app_main at 0.33 s, first frame 0.6 s, LVGL up 0.37 s after app_main, the PSRAM memory test costs 0.43 s
(disable `CONFIG_SPIRAM_MEMTEST`).

## 3. Data Models

- **Snapshot / action:** `marine_ui_snapshot_t` and `marine_ui_action_t` in `ui/marine_ui_v5/.../marine_ui.h` are the contract.
  Do not widen it without changing the UI package's handoff.
- **Config:** SPEC section 4. One JSON document in NVS (`knob` namespace), schema version field, written only by the settings page.
- **Credentials:** the SignalK token and server selection stay in espOS's NVS store. We read with `espos_sk_get_token()`; we do not
  copy or log it.

### 3.1 Path map (defaults, all overridable, all **verify** against the boat)

| Snapshot field | SignalK source | Stale default |
|---|---|---|
| `heading_deg` | `navigation.headingTrue` or `navigation.headingMagnetic`, chosen on the settings page (default true), rad -> deg. The UI labels the unit `°T` or `°M` accordingly (snapshot field `heading_ref`) | `meta.timeout` else 5 s |
| `ap_engaged`, `cts_deg` | autopilot v2 `state`, `target`, deltas on `steering.autopilot.*` | 5 s |
| `rudder_deg` | `steering.rudderAngle` | 5 s |
| `depth_m` | `environment.depth.belowTransducer` | 10 s |
| `voltage_v` | configured battery path, `electrical.batteries.*.voltage` | 30 s |
| `gps_3d_fix` | `navigation.gnss.methodQuality` or position age | 10 s |
| anchor data | `navigation.anchor.state`, `.currentRadius`, `.maxRadius`, `.distanceFromBow`, `.bearingTrue` (rad), `.position` (hoekens-anchor-alarm) | 10 s |
| `active_alarm` | `notifications.navigation.anchor`, `notifications.*gps*` | event driven |
| dimmer levels | configured `electrical.switches.*` paths | 0 (never) |
| `night_palette` | `environment.mode` (`"day"`/`"night"`) | event driven, Day until first value |

## 4. Technology Stack

| Piece | Choice | Why |
|---|---|---|
| Language / SDK | C, ESP-IDF 6.1.x | espOS requires `>=6.1.0,<6.2.0`. Pin the exact version in docs. |
| Base framework | espOS 0.45.x (`espos_core`, `espos_sk`, `espos_ota`) | Wi-Fi portal, NVS config, SignalK client, settings UI, event bus. Pre-1.0 and single maintainer, hence the pinned lock file and the gate in section 9. |
| UI | LVGL 9.3.x, `marine_ui` | Round 240x240, canvas-drawn gauges and icons. |
| Display / touch | `esp_lcd_gc9a01` 2.x, own CST816D driver | Both from the spike. |
| USB | `esp_tinyusb` 2.x | Composite CDC + HID. Takes the native USB pins from USB-Serial/JTAG. |
| Memory | 8 MB octal PSRAM at 80 MHz, LVGL on malloc | LVGL plus espOS boot-looped without it. |
| Flash | 16 MB, espOS 16 MB table: two 6.5 MB app slots, 1.75 MB LittleFS | Verified in the spike. Kept so OTA can come back (section 8). |
| Tests | Unity host tests in `test/host` for the pure logic in `knob_logic` (value parsing, stale rule, steering and night fade, GPS-lost rule), built with a plain host C compiler; a hardware checklist for the rest | The logic that can hurt has no hardware dependency. Run on 2026-11-23 with gcc 14 on an aarch64 Debian host (the boat Pi, the dev machine has no host compiler): 11 tests, 0 failures, no warnings with -Wall -Wextra. |

## 5. Integration Points

- **SignalK server (WS and REST, token):** espOS discovers it (mDNS, manual host fallback), runs the access request and holds
  the token. The knob subscribes and PUTs through `espos_sk`, and does REST through `espos_sk_http`, which sets the bearer
  token, follows the server scheme and reports 401/403 back to espOS so it re-requests. It must never be called from the stream
  task or an espOS event handler (it blocks), so it runs on the actions task only. This answers SPEC question 8: yes, authenticated
  HTTP is available, no hand-rolled `esp_http_client`.
- **Autopilot provider plugin:** only through the v2 autopilot API.
- **Anchor alarm plugin:** the adapter encapsulates the plugin; swapping `hoekens-anchor-alarm` for another plugin means a different adapter
  only.
- **USB host:** HID (profiles) and CDC. No data protocol over CDC, it carries logs only.
- **Boat network:** plain WS/HTTP on the LAN, no TLS (SPEC section 12).

## 6. Security Considerations

- Trust model: a closed boat LAN, the device holds one credential (the SignalK token) in NVS. Nothing else is secret.
- **Token permission:** the access request grants whatever the server's admin approves. `readwrite` is the narrowest level that
  allows writes (SPEC question 9), finer limits are server ACLs. The adapters need write access for
  `PUT` and the autopilot and anchor calls. If the server grants read-only the knob must show an error, not fail silently
  (SPEC question 9).
- **Setup portal is an open AP and espOS's REST API has no key until `httpd.api_key` is set.** Decided 2026-11-23: the API key is
  optional. The boat's instrument Wi-Fi is treated as a trusted network, so the settings page and the REST API are open on it by
  default, as espOS ships. An owner who wants a key sets `httpd.api_key` on the settings page (it has a Generate button), from
  then on every protected call needs it. `CONFIG_ESPOS_HTTPD_AUTH_REQUIRED` (refuse everything until a key exists) stays off.
  espOS closes the setup access point by itself once Wi-Fi works (verified on the bench: the portal reports inactive while
  connected). It comes back after `wifi.portal_after_s` (90 s) without a connection, open unless `wifi.portal_psk` is set, and
  while no key is set the API is reachable through it. Anyone who worries about radio range sets the portal password or a key.
- No logging of tokens, Wi-Fi passwords or full request headers, including on the CDC port.
- USB: anyone with physical access to the cable can reboot into ROM download mode. Same exposure as the BOOT button, accepted.
  Secure boot and flash encryption are off for the MVP.
- Inputs from the network (SignalK values, `meta`) are bounded (string lengths, array sizes) before they reach the snapshot,
  and every adapter reply is size-limited by `espos_sk_http`'s `max_body`.
- Action safety lives in two places on purpose: the UI requires the long press plus confirm turn, and the adapter refuses to send
  when its inputs are stale or the link is down.

## 7. File Structure

The ESP-IDF project is the repository root, so espOS's reusable build and release workflows apply unchanged (they expect
`.idf-version` and `idf.py build` there).

```
signalk-rotary-knob/
  CMakeLists.txt  sdkconfig.defaults  partitions.csv  dependencies.lock  .idf-version  version.txt
  SPEC.md  ARCHITECTURE.md  CHANGELOG.md
  main/                         app_main, boot order, glue
  components/
    board/  lv_port/  input/  knob_net/  knob_model/  knob_actions/ (the adapters and their worker task)  knob_logic/ (pure logic)
    knob_power/  knob_usb/ (+ knob_hid)  knob_config/  knob_api/
    marine_ui/                  from ui/marine_ui_v5/esp_idf_component
  assets/                       splash picture source (tools/png2lvgl.py turns it into C)
  test/host/                    Unity tests of knob_logic on the build machine
  docs/                         manual, hardware, UI design, plans
  spikes/                       small standalone hardware experiments
  ui/marine_ui_v5/prototype/    browser prototype, the design reference
  tools/                        build and flash helper (no machine paths)
```

## 8. Deployment

- **Build:** ESP-IDF 6.1.x, `idf.py -B <build dir outside the tree> build`. The espOS build needs an app signing key
  (`espsecure generate-signing-key --version 2 --scheme rsa3072`), kept outside git. A lost key means a USB reflash, nothing
  more.
- **Flashing:** over USB-Serial/JTAG with the usual automatic reset. The port is the console at all times, TinyUSB takes it
  over only while the USB-HID mode is active (leave that mode, or press the RESET button, to flash).
- **Releases and updates over the air:** see docs/plans/release.md. GitHub Actions builds and signs each release with the
  project key, attaches a full-flash image and an OTA image, and adds the build to `manifest.json` on the `ota` branch, which
  `espos_ota` checks. The 2-slot table and app rollback make a bad update roll back by itself. The firmware is listed in the
  espOS registry, so the signalk-espos-manager plugin and the web flasher can install it.
- **First run:** setup AP, Wi-Fi credentials on a phone, SignalK access request approved in the server admin UI, channels and
  anchor target set on the settings page.
- **Runtime requirements:** 5 V supply, a SignalK server with security on (the knob is a normal device client), the autopilot
  and anchor plugins configured.
- **Persistence:** NVS holds espOS settings, token and the knob config. Nothing else is written, so power loss is safe.
- **USB identity:** Espressif's ready-made TinyUSB ID for a HID-only device, 303A:4004 (2026-11-25). It may be used with the standard class drivers, so the
  firmware needs no PID of its own.
- **Licence:** Apache-2.0, matching the espOS and cockpit code we reuse. Third-party code and its licences are listed in
  `NOTICE`.

## 9. Spike Gate, Risks and Open Items

**Base decision (2026-11-22): espOS, gated.** The gate is the remaining spike measurements. If any fail, the fallback is
espOS components used selectively (`espos_sk`, `espos_config`, `espos_net`) under our own `main`, then plain ESP-IDF.

| Gate | Pass if | Status |
|---|---|---|
| Wi-Fi join and SignalK access request through the espOS portal | Token approved once, survives reboot | **passed 2026-11-23**: joined Wi-Fi, access request sent to the boat server (manual host through a tunnel), approved with readwrite, delta stream connected. The token survived a reboot and a reflash |
| Boot to `SK_STREAM_CONNECTED` | ONLINE and last screen under 10 s (was 4 s for the last screen) | **ONLINE passed 2026-11-23**: 5.2 s after boot by the chip clock (Wi-Fi joining from 2.4 s, server 3.4 s, token check 4.7 s, link 5.0 s, online 5.2 s; manual server). **Last screen**: decided 2026-11-23 by the owner that the splash shows the phases until the token is verified, then the last mode opens with `CONNECTING` until the data arrives (docs/ui-design.md section 4). That is about 6 s, so the 4 s target was dropped for 10 s. **Passed 2026-11-23**: 7.4 s on a boot with a slow Wi-Fi join. Separate finding, 2026-11-23: espOS 0.32 drops its `navigation.datetime` subscription (the SignalK fallback clock) with a single-path unsubscribe once SNTP sets the clock. signalk-server only supports `{"context":"*","unsubscribe":[{"path":"*"}]}`, throws, and closes the stream, the knob reconnects 1.5 s later. Worked around per knob by setting `time.sk_fallback` off (config API or settings page), the knob needs no wall clock. A factory reset brings the default back. Any unsubscribe the knob makes itself would hit the same limit. **Fixed upstream** (espOS 0.32.3 and 0.45.1, which unsubscribes by id on signalk-server 2.39): with espOS 0.45.1 the workaround should no longer be needed, not yet confirmed on the knob |
| espOS alive next to USB composite | setup AP or stream up while CDC+HID enumerated, no health reboot | unconfirmed |
| Stream and REST under LVGL load | no dropped frames above 2 per minute during turning and a heartbeat | untested |
| `espos_sk_http` autopilot `GET` against the real server | 200 with token | untested |

**Implementation order (decided): UI bring-up first.**
1. Promote `spike/` to `firmware/`, split into components, add the Apache-2.0 licence.
2. Compile `marine_ui` on the panel with the demo snapshot, input task feeding it, power and LEDs. Fix what the first run shows.
3. Wi-Fi and token through the portal, measure boot to stream (the remaining gates).
4. `knob_model` and the dimmer adapter (thin vertical slice), then autopilot, then anchor.
5. USB-HID mode, config export/import, hardening items.

Risks:
- `marine_ui` has never been compiled or run on this panel (icon arcs, frame time of the tick ring; curved text was dropped
  2026-11-23). Plan a
  bring-up phase with the demo snapshot before wiring SignalK.
- espOS is pre-1.0. Pin versions, keep `dependencies.lock`, no forks.
- Setup AP and REST API are open until configured (section 6).
- Knob-clock staleness (section 2.5) may be wrong on a bursty network.
- CST816D ghost touches and the push-as-touch coupling: filtered and dead-zoned, confirmed only partly on the bench.

Open items carried from SPEC section 13: dimmer path convention (2), anchor plugin and ack route (3), `meta.timeout` coverage (11),
config export/import (10), token permission (9). The wake-from-dim check and PRESSED-on-screen check still need a person at the board.

## 10. Future Considerations

- OTA with a signed firmware repository (partition table and signing key already in place).
- A companion plugin if shims, snapshots or central config turn out to be needed (adapters can point at it).
- Touch masking around pushes, so the centre can be used for touch again.
- Haptics, a second knob, a custom enclosure and mounting.
- Config export/import and a second-knob clone path.
- Config export/import as JSON from the settings page (planned, after the MVP works).
- USB ID: decided 2026-11-25, 303A:4004 (section 8).
