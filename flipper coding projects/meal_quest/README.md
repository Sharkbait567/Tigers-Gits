# Meal Quest

Flipper Zero gamified meal tracker. Beeps at three daily meal times while the app is open; logging a meal makes an original pixel-art critter eat a fish or a squid.

- Firmware target: Momentum mntm-012 SDK (ufbt-built, Target 7 / API 87.1). Built against Momentum because the Flipper runs it, so it may not load on stock firmware.
- Meal times: M1 11:15 AM, M2 1:00 PM, M3 7:30 PM (edit `meals[]` in `meal_quest.c`)
- Controls when a reminder rings: OK = ate, Left = snooze 10 min, Back = skip. With nothing ringing: OK logs the first pending meal, Back exits.
- Game: 10 points per meal, a level every 100 points (XP bar), streak of consecutive days with 2 or more meals logged
- Saved state: `/ext/apps_data/meal_quest/state.txt`
- Tunable constants are at the top of `meal_quest.c`: points, level size, streak goal, snooze, repeat interval, max beeps

## Install

Copy `meal_quest_v0.1.fap` to `/ext/apps/Tools/` on the Flipper's SD card (qFlipper or Flipper Lab Files browser). Rebuild from source with `ufbt` (Momentum SDK: `ufbt update --index-url=https://up.momentum-fw.dev/firmware/directory.json -c release`).

## Limits (checked against firmware source, mntm-012)

- Reminders only fire while the app is open. The RTC has a single alarm slot and the firmware's Clock alarm owns its callback (a second owner trips a `furi_check`). External apps cannot autostart.
- If the app is opened after a meal time has passed, that meal stays pending and does not beep.

## Version log

- **v0.1** (`meal_quest_v0.1.fap`): first build. Compiles and passes the ufbt app check; not yet tested on hardware.
