# Flipper Swolenator v0.2

Flipper Zero app plus Android phone app. Calisthenics interval timer, One Punch Man (OPM) Workout Challenge counter, and a phone/watch step link that turns steps into run or walk distance.

Successor to Interval Clock v0.1 (same features, plus the phone link). Sibling of Meal Quest and Meta-Bug Detector.

Status: both apps compile and the logic tests pass on a PC. Not yet run on a real Flipper or phone.

## Files

| Path | What |
| --- | --- |
| `Flipper_Swolenator_momentum_api87.fap` | Flipper build against the Momentum SDK (mntm-012, API 87.1). Try this first. |
| `Flipper_Swolenator_official_api88.fap` | Flipper build against official 1.5.1 (API 88.2). Use if the Flipper reports an API mismatch. |
| `Flipper_Swolenator_phone_app.apk` | Android debug build (debug key, sideload). |
| `flipper_app/` | Flipper source: `swolenator.c`, `sw_logic.h` (pure logic), `test_logic.c`, `application.fam` |
| `android_app/` | Android Studio / Gradle project (Kotlin) |

## Flipper app

Menu: Interval Timer, OPM Challenge, Bonus: Dead Hang, Bonus: Stretch, Phone Link (steps).

- **Interval Timer**: work, rest, rounds (saved). 5 s get-ready, 3-2-1 beeps, different beep and vibration for work and rest. OK pauses, Right skips a phase. Defaults 30 s / 30 s / 5 rounds.
- **OPM Challenge**: Floor, Level 0.5, Level 1 to 10 from the OPM page (reps = 10 x level, km = level, Floor and 0.5 are 10 reps and 1 km). Order: push-ups, sit-ups, squats, run or walk, 60 s rest between exercises. Weighted (30 lb) toggle. Felt-easy toggles per exercise, 3 all-easy sessions in a row at the same level shows LEVEL UP READY (it never changes the level itself).
- **Bonus**: dead hang 1 point per 10 s, floor stretch 1 point per 5 min.
- **Phone Link**: starts the BLE serial profile and listens for step lines from the phone app. In the run stage, distance = steps since the stage started / steps per km (walk 1300, run 1000). Up and Down add a manual correction, Left or Right switches walk and run.

Log: `/ext/apps_data/swolenator/sessions.csv`. Settings: `/ext/apps_data/swolenator/settings.bin`.
Columns: `date,time,type,detail,weighted,pushups,situps,squats,km,seconds,easy_pu,easy_su,easy_sq,easy_run,points,steps`.

Build: `ufbt` inside `flipper_app/`. Official SDK: `ufbt update`. Momentum SDK: `ufbt update --index-url=https://up.momentum-fw.dev/firmware/directory.json --channel=release`. Logic tests: `gcc -o test_logic test_logic.c && ./test_logic`.

## Phone link protocol

Phone writes ASCII lines to the Flipper serial service RX characteristic:

```
S,<src>,<count>\n      src = H (Health Connect, steps today, watch) or P (phone step sensor, steps since boot)
```

The Flipper takes a baseline when the run stage starts and uses the difference, so absolute values do not matter. Switching source mid-run rebaselines.

UUIDs (read from the firmware source, `serial_service_uuid.inc`, tag 1.5.1):

- Service `8fe5b3d5-2e7f-4a98-2a48-7acc60fe0000`
- RX (phone writes) `19ed82ae-ed21-4c9d-4145-228e62fe0000`
- TX (Flipper to phone) `19ed82ae-ed21-4c9d-4145-228e61fe0000`

Both characteristics require an authenticated (paired) link.

## Phone app

Kotlin, minSdk 29, compileSdk 36. Health Connect client 1.1.0 (needs AGP 8.9.1 or newer). Sources: Health Connect steps (Pixel Watch, delayed by sync) or the phone step sensor (live). Sends every 3 s. Keeps the screen on while open (no background service yet).

Build: `gradle assembleDebug` in `android_app/`. Set `sdk.dir` in `local.properties` (not committed). The first build took about 23 minutes behind a throttled proxy.

## Setup

1. Install the matching `.fap` on the Flipper (`/ext/apps/Tools/`).
2. Sideload the `.apk`.
3. Flipper: Flipper Swolenator, Phone Link, OK (restarts the radio for a few seconds; the Flipper mobile app cannot connect while it runs).
4. Phone: Allow watch steps (Health Connect), then Connect to Flipper. Enter the PIN if it asks to pair.

## Known limits

- Pixel Watch steps reach Health Connect a few minutes late, so the watch source is not live. Use the phone sensor for live counting.
- The phone app only sends while its screen is on.
- The Flipper's pairing PIN pop-up may not show over a fullscreen app. If so, pair once in Android's Bluetooth settings first.
- The beeps use the speaker directly and ignore the Flipper's sound setting.
- Flipper Swolenator on a patched Momentum build: the correct `.fap` depends on that build's API version, which has not been checked against the device.
