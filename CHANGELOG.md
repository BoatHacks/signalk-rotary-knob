# Changelog

All notable changes to this firmware. The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and the
versions follow [Semantic Versioning](https://semver.org/). Everything before 1.0.0 may still change in incompatible ways.

Each release starts with one summary line right under its heading, at most 127 bytes: boards show it as the update's notes.
To release, set `version.txt` to the version, rename `[Unreleased]` to the version with the date, for example
`## [0.1.0] - 2026-11-30`, and run the "Cut release" workflow (CONTRIBUTING.md).

## [0.3.0] - 2026-12-24
Gauge mode with SignalK zones, readable setup screens, updates that need less memory, dimmer levels.

### Added
- HOME mode: up to eight Home Assistant entities (lights, switches, fans, blinds, heating, media, scenes, locks, sensors),
  straight over Home Assistant's WebSocket API. Off by default.
- A *SignalK* switch on the settings page: off makes a knob for HOME or USB only, with no server, pairing or SignalK modes.
- A double press on the start and no-server screens opens the mode ring, so SETUP and demo mode work without a server.
- GAUGE mode: up to four SignalK values as gauges, coloured by the zones set on the server. Read only.
- `UPDATING FIRMWARE` on the screen while an update is installed.

### Changed
- espOS 0.45.1 (was 0.32.0).

### Fixed
- Acknowledging one alarm no longer acknowledges a different one that follows it.
- A long press sets the motor to neutral while an alarm covers the screen.
- A throttle that could not be sent is tried again for 3 seconds.
- Alarm acknowledge reaches the server with a long notification list too.
- The SignalK stream no longer drops when espOS ends one of its own subscriptions.
- The autopilot shows UNKNOWN, not STANDBY, when the server reports no state: the pilot may be steering. Only standby can be
  sent then.
- The text in the middle of JOIN WI-FI, NO SERVER and RESET was almost black on black.
- No brief switch to USB-HID, and no lost serial port, at every start.
- The anchor radius dial goes to 500 m like the settings page, instead of cutting a larger circle to 150 m.
- The Home Assistant token is only sent to the address it was first used with. After changing the URL, enter a new token.
- Secure connections take their memory from PSRAM: an update could be cut off by a low-memory restart after hours of uptime.
- A dimmer shows its real level, and one at 50 % or less is no longer shown as off.
- Text: the motor limit line fits, settings titles are clear of the arc, SET OVER THE NETWORK fits its pill, the question before
  allowing control names the motor too.
- STANDBY no longer waits behind other requests, and ends a course change that is still going out.
- A second course change made before the pilot reported the first is no longer added twice.

## [0.2.0] - 2026-11-25
First release on the stable channel, the same firmware as 0.1.2.

### Known limits
- Autopilot, anchor and motor have not been used on a boat. Do not rely on them for steering, anchor watch or throttle.
- Updates over the air have been installed and work. Rolling back a bad one and refusing a wrongly signed one have not been
  tried on the hardware.
- Much of the hardware checklist is still open (docs/hardware-checklist.md).

## [0.1.2] - 2026-11-25
A calmer alarm screen and new icons on the mode ring.

### Fixed
- Mode ring: `ANCHOR` was cut at its edge, and the colours did not follow day and night while it was open.

### Changed
- New mode ring icons.
- The alarm screen is opaque and shows one big pulsing symbol with the alarm above and the details below.

## [0.1.1] - 2026-11-25
The knob's settings are easier to use: live brightness and pill menus.

### Changed
- The brightness setting shows on the screen while it is turned, and is stored on leaving it.
- Night mode, heading, HID profile and demo mode are pill menus.
- The anchor dialog opens on Raise anchor while the anchor is dropped.

### Fixed
- The refusal says `CONTROL IS OFF`, as the manual does.

## [0.1.0] - 2026-11-25
First public pre-release: a SignalK helm knob for autopilot, lights, anchor watch and music, plus a USB-HID mode.

### Added
- Autopilot mode: engage and standby with a confirm turn, heading target, wind and route screens, tack (#7).
- Anchor mode: watch circle with the boat's track, drop, move and raise with a dialog, drag alarm.
- Lights mode: relays and dimmer channels over SignalK.
- Music mode for the signalk-jukebox plugin: master and zone volume, play, pause, next and previous (#6).
- USB-HID mode: chartplotter, media or navigation keys. The knob shows up as a USB device only in this mode.
- Motor mode: throttle with arming, soft limits and a fall back to neutral, off by default, no motor driven yet (#8).
- Settings screen on the knob (#5) with a page to switch each mode on or off, REST API for config and mode changes (#3).
- Demo mode with a simulated boat (#4), and an automatic tour of every mode with or without the inputs drawn (#10).
- LED levels for lights and music (#9).
- Night palette following `environment.mode`, or set to day or night by hand.
- Dimming and screen off after idle, wake on touch without acting on that touch.
- Signed OTA updates from this project's manifest, with rollback.
- User manual (#2).
