// Flipper Swolenator for Flipper Zero (formerly Interval Clock)
//  - Interval Timer: work / rest / rounds, 5 s get-ready, 3-2-1 beeps
//  - OPM Challenge: guided session (push-ups, sit-ups, squats, run/walk) for the chosen level,
//    60 s rest between exercises, felt-easy toggles, 3-in-a-row level-up streak, CSV log
//  - Phone Link: BLE serial from the Swolenator phone app delivers step counts (watch via Health
//    Connect, or the phone step sensor); the run stage turns them into km
//  - Bonus: dead hang (1 pt / 10 s) and floor stretch (1 pt / 5 min) stopwatches
// Level data and rules come from the OPM Workout Challenge page; the math lives in ic_logic.h.

#include <furi.h>
#include <furi_hal.h>
#include <gui/gui.h>
#include <input/input.h>
#include <notification/notification_messages.h>
#include <storage/storage.h>
#include <bt/bt_service/bt.h>
#include <profiles/serial_profile.h>
#include <stdio.h>
#include <string.h>

#include "sw_logic.h"

#define DATA_ROOT "/ext/apps_data"
#define DATA_DIR "/ext/apps_data/swolenator"
#define CFG_PATH DATA_DIR "/settings.bin"
#define LOG_PATH DATA_DIR "/sessions.csv"
#define CFG_VER 1

typedef enum {
    ScMenu,
    ScIntSetup,
    ScIntRun,
    ScOpmSetup,
    ScOpmRun,
    ScOpmSummary,
    ScBonus,
    ScLink,
} Screen;

typedef enum { SndNone, SndTick, SndWork, SndRest, SndDone, SndRep, SndStage } Snd;

typedef struct {
    uint8_t ver;
    uint16_t work_s;
    uint16_t rest_s;
    uint8_t rounds;
    uint8_t level_idx;
    uint8_t weighted;
    uint8_t easy_streak;
    uint8_t streak_idx;
} Config;

typedef struct {
    Config cfg;
    Screen screen;
    uint8_t cursor;
    bool running;
    char toast[32];
    uint32_t toast_until;

    // interval timer
    IcInt it;

    // OPM session
    uint8_t stage; // 0 push-ups, 1 sit-ups, 2 squats, 3 run/walk
    bool in_rest;
    uint32_t rest_ms;
    uint16_t reps[3];
    uint16_t km10;
    uint32_t session_ms;
    uint32_t run_ms;
    bool easy[4];
    int16_t km_adj; // manual correction in tenths of km, added to the step-derived distance
    uint8_t run_pace; // 0 walk, 1 run (steps per km differ)
    uint32_t steps_walked;

    // phone link
    IcSteps steps;
    uint8_t link; // 0 off, 1 starting, 2 on
    uint8_t link_req; // 0 none, 1 start, 2 stop (executed outside the mutex)
    uint32_t last_rx;
    char line[24];
    uint8_t line_len;
    Bt* bt;
    FuriHalBleProfileBase* ble;
    FuriStreamBuffer* rx;

    // bonus
    uint8_t bonus_kind; // 0 hang, 1 stretch
    bool bonus_on;
    uint32_t bonus_ms;

    Snd snd;
    uint32_t last_tick;

    FuriMutex* mutex;
    FuriMessageQueue* queue;
    ViewPort* vp;
    Gui* gui;
    NotificationApp* notif;
    Storage* storage;
} App;

static const char* const EX_NAMES[3] = {"PUSH-UPS", "SIT-UPS", "SQUATS"};
#define MENU_COUNT 5
static const char* const MENU_ITEMS[MENU_COUNT] = {
    "Interval Timer", "OPM Challenge", "Bonus: Dead Hang", "Bonus: Stretch", "Phone Link (steps)"};

// ---------------------------------------------------------------- persistence
static void cfg_defaults(Config* c) {
    memset(c, 0, sizeof(*c));
    c->ver = CFG_VER;
    c->work_s = 30;
    c->rest_s = 30;
    c->rounds = 5;
    c->level_idx = 1; // Level 0.5; change on the OPM setup screen
    c->streak_idx = 255;
}

static void cfg_load(App* app) {
    cfg_defaults(&app->cfg);
    File* f = storage_file_alloc(app->storage);
    if(storage_file_open(f, CFG_PATH, FSAM_READ, FSOM_OPEN_EXISTING)) {
        Config tmp;
        if(storage_file_read(f, &tmp, sizeof(tmp)) == sizeof(tmp) && tmp.ver == CFG_VER &&
           tmp.level_idx < IC_LEVEL_COUNT && tmp.rounds >= 1 && tmp.rounds <= 99 &&
           tmp.work_s >= 5 && tmp.work_s <= 600 && tmp.rest_s <= 600) {
            app->cfg = tmp;
        }
    }
    storage_file_close(f);
    storage_file_free(f);
}

static void ensure_dirs(App* app) {
    storage_simply_mkdir(app->storage, DATA_ROOT);
    storage_simply_mkdir(app->storage, DATA_DIR);
}

static void cfg_save(App* app) {
    ensure_dirs(app);
    File* f = storage_file_alloc(app->storage);
    if(storage_file_open(f, CFG_PATH, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        storage_file_write(f, &app->cfg, sizeof(app->cfg));
    }
    storage_file_close(f);
    storage_file_free(f);
}

static bool log_line(App* app, const char* line) {
    ensure_dirs(app);
    bool ok = false;
    File* f = storage_file_alloc(app->storage);
    if(storage_file_open(f, LOG_PATH, FSAM_WRITE, FSOM_OPEN_APPEND)) {
        if(storage_file_size(f) == 0) {
            const char* hdr =
                "date,time,type,detail,weighted,pushups,situps,squats,km,seconds,"
                "easy_pu,easy_su,easy_sq,easy_run,points,steps\n";
            storage_file_write(f, hdr, strlen(hdr));
        }
        ok = storage_file_write(f, line, strlen(line)) == strlen(line);
    }
    storage_file_close(f);
    storage_file_free(f);
    return ok;
}

static void toast(App* app, const char* msg) {
    snprintf(app->toast, sizeof(app->toast), "%s", msg);
    app->toast_until = furi_get_tick() + 3000;
}

// ---------------------------------------------------------------- sound
static void beep(float freq, uint32_t ms) {
    if(furi_hal_speaker_acquire(50)) {
        furi_hal_speaker_start(freq, 0.6f);
        furi_delay_ms(ms);
        furi_hal_speaker_stop();
        furi_hal_speaker_release();
    }
}

static void play(App* app, Snd s) {
    switch(s) {
    case SndTick:
        beep(880.0f, 70);
        break;
    case SndWork:
        notification_message(app->notif, &sequence_single_vibro);
        beep(1319.0f, 300);
        break;
    case SndRest:
        notification_message(app->notif, &sequence_double_vibro);
        beep(523.0f, 300);
        break;
    case SndDone:
        notification_message(app->notif, &sequence_success);
        break;
    case SndRep:
        beep(988.0f, 30);
        break;
    case SndStage:
        notification_message(app->notif, &sequence_double_vibro);
        beep(1175.0f, 250);
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------- helpers
static uint16_t target_reps(App* app) {
    return ic_level_reps(app->cfg.level_idx);
}
static uint16_t target_km10(App* app) {
    return ic_level_km10(app->cfg.level_idx);
}

static void fmt_mmss(char* out, size_t n, uint32_t ms) {
    uint32_t s = ms / 1000;
    snprintf(out, n, "%02lu:%02lu", (unsigned long)(s / 60), (unsigned long)(s % 60));
}

static void opm_begin(App* app) {
    app->stage = 0;
    app->in_rest = false;
    app->rest_ms = 0;
    memset(app->reps, 0, sizeof(app->reps));
    app->km10 = 0;
    app->km_adj = 0;
    app->steps_walked = 0;
    app->run_pace = app->cfg.level_idx < 2 ? 0 : 1; // walking is fine at Floor and 0.5
    ic_steps_end(&app->steps);
    app->session_ms = 0;
    app->run_ms = 0;
    memset(app->easy, 0, sizeof(app->easy));
    app->cursor = 0;
    app->screen = ScOpmRun;
}

static void opm_recalc_km(App* app) {
    int v = (int)ic_steps_km10(ic_steps_delta(&app->steps), app->run_pace) + app->km_adj;
    app->km10 = (uint16_t)(v < 0 ? 0 : (v > 999 ? 999 : v));
}

// Leave the rest screen and start the next exercise. Entering the run stage starts step tracking.
static void opm_enter_next(App* app) {
    app->rest_ms = 0;
    app->in_rest = false;
    app->stage++;
    if(app->stage == 3) ic_steps_begin(&app->steps);
    app->snd = SndWork;
}

static void opm_next_stage(App* app) {
    // called when the current exercise is finished
    app->in_rest = true;
    app->rest_ms = IC_OPM_REST_MS;
    app->snd = SndStage;
}

static void opm_save(App* app) {
    DateTime dt;
    furi_hal_rtc_get_datetime(&dt);
    bool all_easy = app->easy[0] && app->easy[1] && app->easy[2] && app->easy[3];
    app->cfg.easy_streak = ic_streak_update(
        app->cfg.easy_streak, app->cfg.streak_idx, app->cfg.level_idx, all_easy);
    app->cfg.streak_idx = app->cfg.level_idx;
    char line[200];
    snprintf(
        line,
        sizeof(line),
        "%04u-%02u-%02u,%02u:%02u,OPM,%s,%u,%u,%u,%u,%u.%u,%lu,%u,%u,%u,%u,,%lu\n",
        dt.year,
        dt.month,
        dt.day,
        dt.hour,
        dt.minute,
        ic_level_name(app->cfg.level_idx),
        app->cfg.weighted,
        app->reps[0],
        app->reps[1],
        app->reps[2],
        app->km10 / 10,
        app->km10 % 10,
        (unsigned long)(app->session_ms / 1000),
        app->easy[0],
        app->easy[1],
        app->easy[2],
        app->easy[3],
        (unsigned long)app->steps_walked);
    bool ok = log_line(app, line);
    cfg_save(app);
    if(!ok) {
        toast(app, "Log write failed");
    } else if(app->cfg.easy_streak >= IC_EASY_NEEDED) {
        toast(app, "Saved. LEVEL UP READY!");
    } else {
        char m[32];
        snprintf(m, sizeof(m), "Saved. Easy streak %u/3", app->cfg.easy_streak);
        toast(app, m);
    }
}

static void bonus_save(App* app) {
    uint32_t secs = app->bonus_ms / 1000;
    uint32_t pts = app->bonus_kind == 0 ? ic_hang_points(secs) : ic_stretch_points(secs);
    DateTime dt;
    furi_hal_rtc_get_datetime(&dt);
    char line[160];
    snprintf(
        line,
        sizeof(line),
        "%04u-%02u-%02u,%02u:%02u,BONUS,%s,,,,,,%lu,,,,,%lu,\n",
        dt.year,
        dt.month,
        dt.day,
        dt.hour,
        dt.minute,
        app->bonus_kind == 0 ? "dead_hang" : "stretch",
        (unsigned long)secs,
        (unsigned long)pts);
    if(log_line(app, line)) {
        char m[32];
        snprintf(m, sizeof(m), "Saved: %lu pts", (unsigned long)pts);
        toast(app, m);
    } else {
        toast(app, "Log write failed");
    }
    app->bonus_ms = 0;
    app->bonus_on = false;
}

// ---------------------------------------------------------------- per-frame update
static void app_update(App* app, uint32_t dt_ms) {
    switch(app->screen) {
    case ScIntRun: {
        uint8_t ev = ic_int_advance(&app->it, dt_ms);
        if(ev & IC_EV_DONE) {
            app->snd = SndDone;
        } else if(ev & IC_EV_PHASE) {
            app->snd = (app->it.phase == IcPhaseRest) ? SndRest : SndWork;
        } else if(ev & IC_EV_COUNTDOWN) {
            app->snd = SndTick;
        }
        break;
    }
    case ScOpmRun:
        app->session_ms += dt_ms;
        if(app->in_rest) {
            if(dt_ms >= app->rest_ms) {
                opm_enter_next(app);
            } else {
                uint32_t before = (app->rest_ms + 999) / 1000;
                app->rest_ms -= dt_ms;
                uint32_t after = (app->rest_ms + 999) / 1000;
                if(after != before && after >= 1 && after <= 3) app->snd = SndTick;
            }
        } else if(app->stage == 3) {
            app->run_ms += dt_ms;
            opm_recalc_km(app);
        }
        break;
    case ScBonus:
        if(app->bonus_on) app->bonus_ms += dt_ms;
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------- input
static void adjust(App* app, int dir, bool fast) {
    Config* c = &app->cfg;
    if(app->screen == ScIntSetup) {
        int step = fast ? 15 : 5;
        if(app->cursor == 0) {
            int v = c->work_s + dir * step;
            c->work_s = (uint16_t)(v < 5 ? 5 : (v > 600 ? 600 : v));
        } else if(app->cursor == 1) {
            int v = c->rest_s + dir * step;
            c->rest_s = (uint16_t)(v < 0 ? 0 : (v > 600 ? 600 : v));
        } else if(app->cursor == 2) {
            int v = c->rounds + dir;
            c->rounds = (uint8_t)(v < 1 ? 1 : (v > 99 ? 99 : v));
        }
    } else if(app->screen == ScOpmSetup) {
        if(app->cursor == 0) {
            int v = c->level_idx + dir;
            c->level_idx = (uint8_t)(v < 0 ? 0 : (v >= IC_LEVEL_COUNT ? IC_LEVEL_COUNT - 1 : v));
        } else if(app->cursor == 1) {
            c->weighted = !c->weighted;
        }
    }
}

static void handle_input(App* app, InputEvent* e) {
    bool press = (e->type == InputTypeShort);
    bool rep = (e->type == InputTypeRepeat);
    if(!press && !rep && e->type != InputTypeLong) return;

    switch(app->screen) {
    case ScMenu:
        if(!press) break;
        if(e->key == InputKeyUp && app->cursor > 0) app->cursor--;
        else if(e->key == InputKeyDown && app->cursor < MENU_COUNT - 1) app->cursor++;
        else if(e->key == InputKeyBack) app->running = false;
        else if(e->key == InputKeyOk) {
            uint8_t c = app->cursor;
            app->cursor = 0;
            if(c == 0) app->screen = ScIntSetup;
            else if(c == 1) app->screen = ScOpmSetup;
            else if(c == 4) app->screen = ScLink;
            else {
                app->screen = ScBonus;
                app->bonus_kind = (c == 2) ? 0 : 1;
                app->bonus_on = false;
                app->bonus_ms = 0;
            }
        }
        break;

    case ScIntSetup:
        if(e->key == InputKeyBack && press) {
            cfg_save(app);
            app->screen = ScMenu;
            app->cursor = 0;
        } else if(e->key == InputKeyUp && press && app->cursor > 0) app->cursor--;
        else if(e->key == InputKeyDown && press && app->cursor < 3) app->cursor++;
        else if(e->key == InputKeyLeft) adjust(app, -1, rep);
        else if(e->key == InputKeyRight) adjust(app, +1, rep);
        else if(e->key == InputKeyOk && press) {
            cfg_save(app);
            ic_int_start(&app->it, app->cfg.work_s, app->cfg.rest_s, app->cfg.rounds);
            app->screen = ScIntRun;
            app->snd = SndWork;
        }
        break;

    case ScIntRun:
        if(!press) break;
        if(e->key == InputKeyBack) {
            app->screen = ScIntSetup;
            app->cursor = 0;
        } else if(app->it.phase == IcPhaseDone) {
            app->screen = ScIntSetup;
            app->cursor = 0;
        } else if(e->key == InputKeyOk) {
            app->it.paused = !app->it.paused;
        } else if(e->key == InputKeyRight) {
            uint8_t ev = ic_int_skip(&app->it);
            if(ev & IC_EV_DONE) app->snd = SndDone;
            else app->snd = (app->it.phase == IcPhaseRest) ? SndRest : SndWork;
        }
        break;

    case ScOpmSetup:
        if(e->key == InputKeyBack && press) {
            cfg_save(app);
            app->screen = ScMenu;
            app->cursor = 1;
        } else if(e->key == InputKeyUp && press && app->cursor > 0) app->cursor--;
        else if(e->key == InputKeyDown && press && app->cursor < 2) app->cursor++;
        else if(e->key == InputKeyLeft && press) adjust(app, -1, false);
        else if(e->key == InputKeyRight && press) adjust(app, +1, false);
        else if(e->key == InputKeyOk && press) {
            if(app->cursor == 1) adjust(app, 0, false);
            else {
                cfg_save(app);
                opm_begin(app);
                app->snd = SndWork;
            }
        }
        break;

    case ScOpmRun:
        if(e->key == InputKeyBack && press) {
            ic_steps_end(&app->steps);
            app->screen = ScOpmSetup;
            app->cursor = 2;
            break;
        }
        if(app->in_rest) {
            if((e->key == InputKeyOk || e->key == InputKeyRight) && press) opm_enter_next(app);
        } else if(app->stage < 3) {
            uint16_t* r = &app->reps[app->stage];
            if((e->key == InputKeyOk || e->key == InputKeyUp)) {
                if(*r < 999) (*r)++;
                app->snd = SndRep;
                if(*r >= target_reps(app)) opm_next_stage(app);
            } else if(e->key == InputKeyDown) {
                if(*r > 0) (*r)--;
            } else if(e->key == InputKeyRight && press) {
                opm_next_stage(app); // finish early with fewer reps
            }
        } else {
            // run / walk stage: Up/Down adjust distance, OK finishes
            if(e->key == InputKeyUp) {
                if(app->km10 < 999) app->km_adj++;
                opm_recalc_km(app);
            } else if(e->key == InputKeyDown) {
                if(app->km10 > 0) app->km_adj--;
                opm_recalc_km(app);
            } else if((e->key == InputKeyLeft || e->key == InputKeyRight) && press) {
                app->run_pace = !app->run_pace;
                opm_recalc_km(app);
            } else if(e->key == InputKeyOk && press) {
                opm_recalc_km(app);
                app->steps_walked = ic_steps_delta(&app->steps);
                ic_steps_end(&app->steps);
                app->screen = ScOpmSummary;
                app->cursor = 0;
                app->snd = SndDone;
            }
        }
        break;

    case ScOpmSummary:
        if(!press) break;
        if(e->key == InputKeyBack) {
            app->screen = ScMenu;
            app->cursor = 1;
            toast(app, "Discarded");
        } else if(e->key == InputKeyUp && app->cursor > 0) app->cursor--;
        else if(e->key == InputKeyDown && app->cursor < 4) app->cursor++;
        else if(e->key == InputKeyOk) {
            if(app->cursor < 4) app->easy[app->cursor] = !app->easy[app->cursor];
            else {
                opm_save(app);
                app->screen = ScMenu;
                app->cursor = 1;
            }
        }
        break;

    case ScLink:
        if(!press) break;
        if(e->key == InputKeyBack) {
            app->screen = ScMenu;
            app->cursor = 4;
        } else if(e->key == InputKeyOk) {
            if(app->link == 0) {
                app->link = 1;
                app->link_req = 1;
            } else if(app->link == 2) {
                app->link_req = 2;
            }
        }
        break;

    case ScBonus:
        if(!press) break;
        if(e->key == InputKeyBack) {
            app->screen = ScMenu;
            app->cursor = app->bonus_kind == 0 ? 2 : 3;
        } else if(e->key == InputKeyOk) {
            app->bonus_on = !app->bonus_on;
        } else if(e->key == InputKeyDown && app->bonus_ms >= 1000) {
            bonus_save(app);
        }
        break;
    }
}

// ---------------------------------------------------------------- drawing
static void draw_title(Canvas* c, const char* t) {
    canvas_set_font(c, FontPrimary);
    canvas_draw_str(c, 2, 10, t);
    canvas_draw_line(c, 0, 13, 127, 13);
}

static void draw_row(Canvas* c, int y, bool sel, const char* label, const char* val) {
    canvas_set_font(c, FontSecondary);
    if(sel) {
        canvas_draw_box(c, 0, y - 9, 128, 11);
        canvas_set_color(c, ColorWhite);
    }
    canvas_draw_str(c, 4, y, label);
    if(val) canvas_draw_str_aligned(c, 124, y, AlignRight, AlignBottom, val);
    canvas_set_color(c, ColorBlack);
}

static void draw_cb(Canvas* c, void* ctx) {
    App* app = ctx;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    char a[72], b[24];
    canvas_clear(c);
    canvas_set_color(c, ColorBlack);

    switch(app->screen) {
    case ScMenu:
        draw_title(c, "Interval Clock");
        for(uint8_t i = 0; i < MENU_COUNT; i++) {
            int y = 23 + i * 9;
            canvas_set_font(c, FontSecondary);
            if(app->cursor == i) {
                canvas_draw_box(c, 0, y - 8, 128, 9);
                canvas_set_color(c, ColorWhite);
            }
            canvas_draw_str(c, 4, y, MENU_ITEMS[i]);
            if(i == 4 && app->link == 2)
                canvas_draw_str_aligned(c, 124, y, AlignRight, AlignBottom, "ON");
            canvas_set_color(c, ColorBlack);
        }
        if(furi_get_tick() < app->toast_until) {
            canvas_set_font(c, FontSecondary);
            canvas_draw_str_aligned(c, 126, 10, AlignRight, AlignBottom, app->toast);
        }
        break;

    case ScIntSetup:
        draw_title(c, "Interval Timer");
        snprintf(a, sizeof(a), "%us", app->cfg.work_s);
        draw_row(c, 25, app->cursor == 0, "Work", a);
        snprintf(a, sizeof(a), "%us", app->cfg.rest_s);
        draw_row(c, 36, app->cursor == 1, "Rest", a);
        snprintf(a, sizeof(a), "%u", app->cfg.rounds);
        draw_row(c, 47, app->cursor == 2, "Rounds", a);
        draw_row(c, 58, app->cursor == 3, "START  (OK)", NULL);
        break;

    case ScIntRun: {
        const char* ph = app->it.phase == IcPhasePrep   ? "GET READY" :
                         app->it.phase == IcPhaseWork   ? "WORK" :
                         app->it.phase == IcPhaseRest   ? "REST" :
                                                          "DONE!";
        canvas_set_font(c, FontPrimary);
        canvas_draw_str(c, 2, 10, ph);
        if(app->it.phase != IcPhaseDone) {
            snprintf(a, sizeof(a), "Round %u/%u", app->it.round ? app->it.round : 1, app->it.rounds);
            canvas_set_font(c, FontSecondary);
            canvas_draw_str_aligned(c, 126, 10, AlignRight, AlignBottom, a);
            fmt_mmss(a, sizeof(a), app->it.remain_ms + 999);
            canvas_set_font(c, FontBigNumbers);
            canvas_draw_str_aligned(c, 64, 42, AlignCenter, AlignCenter, a);
            // progress bar of current phase
            uint32_t total = app->it.phase == IcPhasePrep ? app->it.prep_s * 1000UL :
                             app->it.phase == IcPhaseWork ? app->it.work_s * 1000UL :
                                                            app->it.rest_s * 1000UL;
            if(total) {
                uint32_t w = 124UL * (total - app->it.remain_ms) / total;
                canvas_draw_frame(c, 1, 56, 126, 6);
                canvas_draw_box(c, 2, 57, (size_t)w, 4);
            }
            if(app->it.paused) {
                canvas_set_font(c, FontSecondary);
                canvas_draw_str(c, 2, 24, "PAUSED");
            }
        } else {
            canvas_set_font(c, FontSecondary);
            snprintf(a, sizeof(a), "%u rounds complete", app->it.rounds);
            canvas_draw_str_aligned(c, 64, 36, AlignCenter, AlignCenter, a);
            canvas_draw_str_aligned(c, 64, 52, AlignCenter, AlignCenter, "Press any button");
        }
        break;
    }

    case ScOpmSetup:
        draw_title(c, "OPM Challenge");
        snprintf(a, sizeof(a), "%s", ic_level_name(app->cfg.level_idx));
        draw_row(c, 25, app->cursor == 0, "Level", a);
        draw_row(c, 36, app->cursor == 1, "Weighted (30 lb)", app->cfg.weighted ? "ON" : "off");
        draw_row(c, 47, app->cursor == 2, "START  (OK)", NULL);
        canvas_set_font(c, FontSecondary);
        snprintf(
            a, sizeof(a), "%s: %ux3 + %u.%ukm", ic_level_rank(app->cfg.level_idx),
            target_reps(app), target_km10(app) / 10, target_km10(app) % 10);
        canvas_draw_str(c, 2, 62, a);
        break;

    case ScOpmRun:
        if(app->in_rest) {
            draw_title(c, "REST");
            fmt_mmss(a, sizeof(a), app->rest_ms + 999);
            canvas_set_font(c, FontBigNumbers);
            canvas_draw_str_aligned(c, 64, 36, AlignCenter, AlignCenter, a);
            canvas_set_font(c, FontSecondary);
            const char* nx = app->stage < 2 ? EX_NAMES[app->stage + 1] : "RUN / WALK";
            snprintf(a, sizeof(a), "Next: %s  (OK skips)", nx);
            canvas_draw_str_aligned(c, 64, 62, AlignCenter, AlignBottom, a);
        } else if(app->stage < 3) {
            draw_title(c, EX_NAMES[app->stage]);
            snprintf(a, sizeof(a), "%u", app->reps[app->stage]);
            canvas_set_font(c, FontBigNumbers);
            canvas_draw_str_aligned(c, 64, 31, AlignCenter, AlignCenter, a);
            snprintf(a, sizeof(a), "of %u reps", target_reps(app));
            canvas_set_font(c, FontPrimary);
            canvas_draw_str_aligned(c, 64, 49, AlignCenter, AlignCenter, a);
            canvas_set_font(c, FontSecondary);
            canvas_draw_str_aligned(c, 64, 62, AlignCenter, AlignBottom, "OK +1   Down -1   Right done");
        } else {
            draw_title(c, app->run_pace ? "RUN" : "WALK");
            snprintf(a, sizeof(a), "%u.%u / %u.%u km", app->km10 / 10, app->km10 % 10,
                target_km10(app) / 10, target_km10(app) % 10);
            canvas_set_font(c, FontPrimary);
            canvas_draw_str_aligned(c, 64, 24, AlignCenter, AlignCenter, a);
            fmt_mmss(b, sizeof(b), app->run_ms);
            canvas_set_font(c, FontBigNumbers);
            canvas_draw_str_aligned(c, 64, 43, AlignCenter, AlignCenter, b);
            canvas_set_font(c, FontSecondary);
            if(app->steps.have && app->steps.tracking) {
                snprintf(a, sizeof(a), "%c %lu st", app->steps.src, (unsigned long)ic_steps_delta(&app->steps));
                canvas_draw_str_aligned(c, 126, 10, AlignRight, AlignBottom, a);
            }
            canvas_draw_str_aligned(c, 64, 63, AlignCenter, AlignBottom, "Up/Dn adj Lt W/R OK end");
        }
        break;

    case ScOpmSummary: {
        draw_title(c, "Felt easy?");
        const char* labs[4] = {"Push-ups", "Sit-ups", "Squats", "Run/walk"};
        for(uint8_t i = 0; i < 4; i++) {
            if(i < 3) snprintf(a, sizeof(a), "%s (%u)", labs[i], app->reps[i]);
            else snprintf(a, sizeof(a), "%s (%u.%ukm)", labs[i], app->km10 / 10, app->km10 % 10);
            int y = 23 + i * 9;
            canvas_set_font(c, FontSecondary);
            if(app->cursor == i) {
                canvas_draw_box(c, 0, y - 8, 128, 9);
                canvas_set_color(c, ColorWhite);
            }
            canvas_draw_str(c, 4, y, a);
            canvas_draw_str_aligned(c, 124, y, AlignRight, AlignBottom, app->easy[i] ? "[x]" : "[ ]");
            canvas_set_color(c, ColorBlack);
        }
        {
            int y = 60;
            if(app->cursor == 4) {
                canvas_draw_box(c, 0, y - 8, 128, 10);
                canvas_set_color(c, ColorWhite);
            }
            fmt_mmss(b, sizeof(b), app->session_ms);
            snprintf(a, sizeof(a), "SAVE session  %s", b);
            canvas_draw_str(c, 4, y, a);
            canvas_set_color(c, ColorBlack);
        }
        break;
    }

    case ScLink: {
        draw_title(c, "Phone Link");
        canvas_set_font(c, FontSecondary);
        bool fresh = app->steps.have && (furi_get_tick() - app->last_rx) < 15000;
        const char* st = app->link == 0 ? "Link: OFF" :
                         app->link == 1 ? "Starting Bluetooth..." :
                         fresh          ? "LINKED to phone" :
                                          "Waiting for phone app...";
        canvas_draw_str(c, 4, 25, st);
        if(app->steps.have) {
            canvas_draw_str(c, 4, 36, app->steps.src == 'H' ? "Source: watch (Health Connect)" : "Source: phone step sensor");
            snprintf(a, sizeof(a), "Count: %lu", (unsigned long)app->steps.latest);
            canvas_draw_str(c, 4, 47, a);
        } else {
            canvas_draw_str(c, 4, 36, "No step data yet");
        }
        canvas_draw_str_aligned(
            c, 64, 63, AlignCenter, AlignBottom, app->link == 0 ? "OK start link" : app->link == 2 ? "OK stop link" : "please wait");
        break;
    }

    case ScBonus: {
        draw_title(c, app->bonus_kind == 0 ? "Dead Hang" : "Floor Stretch");
        fmt_mmss(a, sizeof(a), app->bonus_ms);
        canvas_set_font(c, FontBigNumbers);
        canvas_draw_str_aligned(c, 64, 33, AlignCenter, AlignCenter, a);
        uint32_t secs = app->bonus_ms / 1000;
        uint32_t pts = app->bonus_kind == 0 ? ic_hang_points(secs) : ic_stretch_points(secs);
        canvas_set_font(c, FontPrimary);
        snprintf(a, sizeof(a), "%lu pts", (unsigned long)pts);
        canvas_draw_str_aligned(c, 64, 52, AlignCenter, AlignCenter, a);
        canvas_set_font(c, FontSecondary);
        canvas_draw_str_aligned(
            c, 64, 63, AlignCenter, AlignBottom, app->bonus_on ? "OK pause" : "OK start  Down save");
        if(furi_get_tick() < app->toast_until)
            canvas_draw_str_aligned(c, 126, 10, AlignRight, AlignBottom, app->toast);
        break;
    }
    }
    furi_mutex_release(app->mutex);
}

static void input_cb(InputEvent* ev, void* ctx) {
    App* app = ctx;
    furi_message_queue_put(app->queue, ev, 0);
}

// ---------------------------------------------------------------- phone link
static uint16_t serial_cb(SerialServiceEvent event, void* ctx) {
    App* app = ctx;
    if(event.event == SerialServiceEventTypeDataReceived) {
        furi_stream_buffer_send(app->rx, event.data.buffer, event.data.size, 0);
        return (uint16_t)furi_stream_buffer_spaces_available(app->rx);
    }
    return 0;
}

static void link_start(App* app) {
    app->ble = bt_profile_start(app->bt, ble_profile_serial, NULL);
    if(app->ble) {
        ble_profile_serial_set_event_callback(app->ble, 256, serial_cb, app);
        app->link = 2;
    } else {
        app->link = 0;
        toast(app, "Bluetooth start failed");
    }
}

static void link_stop(App* app) {
    if(app->ble) ble_profile_serial_set_event_callback(app->ble, 0, NULL, NULL);
    bt_profile_restore_default(app->bt);
    app->ble = NULL;
    app->link = 0;
    ic_steps_init(&app->steps);
}

static void link_drain(App* app) {
    uint8_t tmp[32];
    size_t n;
    while((n = furi_stream_buffer_receive(app->rx, tmp, sizeof(tmp), 0)) > 0) {
        for(size_t i = 0; i < n; i++) {
            char ch = (char)tmp[i];
            if(ch == '\n' || ch == '\r') {
                if(app->line_len) {
                    app->line[app->line_len] = 0;
                    char src;
                    uint32_t count;
                    if(ic_parse_step_line(app->line, &src, &count)) {
                        ic_steps_feed(&app->steps, src, count);
                        app->last_rx = furi_get_tick();
                    }
                    app->line_len = 0;
                }
            } else if(app->line_len < sizeof(app->line) - 1) {
                app->line[app->line_len++] = ch;
            } else {
                app->line_len = 0; // overlong garbage: drop it
            }
        }
    }
}

// ---------------------------------------------------------------- main
int32_t swolenator_main(void* p) {
    UNUSED(p);
    App* app = malloc(sizeof(App));
    memset(app, 0, sizeof(App));
    app->running = true;
    app->screen = ScMenu;
    app->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    app->queue = furi_message_queue_alloc(16, sizeof(InputEvent));
    app->storage = furi_record_open(RECORD_STORAGE);
    app->notif = furi_record_open(RECORD_NOTIFICATION);
    app->bt = furi_record_open(RECORD_BT);
    app->rx = furi_stream_buffer_alloc(256, 1);
    ic_steps_init(&app->steps);
    cfg_load(app);

    app->vp = view_port_alloc();
    view_port_draw_callback_set(app->vp, draw_cb, app);
    view_port_input_callback_set(app->vp, input_cb, app);
    app->gui = furi_record_open(RECORD_GUI);
    gui_add_view_port(app->gui, app->vp, GuiLayerFullscreen);
    notification_message(app->notif, &sequence_display_backlight_enforce_on);

    app->last_tick = furi_get_tick();
    while(app->running) {
        InputEvent ev;
        bool got = furi_message_queue_get(app->queue, &ev, 50) == FuriStatusOk;

        uint32_t now = furi_get_tick();
        uint32_t dt = now - app->last_tick;
        app->last_tick = now;

        furi_mutex_acquire(app->mutex, FuriWaitForever);
        app->snd = SndNone;
        if(got) handle_input(app, &ev);
        link_drain(app);
        // timers run on tick time; a long beep blocks the loop, so clamp to avoid jumps
        app_update(app, dt > 500 ? 500 : dt);
        Snd s = app->snd;
        furi_mutex_release(app->mutex);

        view_port_update(app->vp);
        if(app->link_req) {
            uint8_t r = app->link_req;
            app->link_req = 0;
            if(r == 1) {
                furi_delay_ms(150); // let the "Starting" frame draw; the radio restart blocks for a few seconds
                link_start(app);
            } else {
                link_stop(app);
            }
            view_port_update(app->vp);
        }
        if(s != SndNone) play(app, s); // beep time is picked up by the next dt, so the clock stays true
    }

    cfg_save(app);
    if(app->link) link_stop(app);
    notification_message(app->notif, &sequence_display_backlight_enforce_auto);
    gui_remove_view_port(app->gui, app->vp);
    view_port_free(app->vp);
    furi_record_close(RECORD_GUI);
    furi_record_close(RECORD_NOTIFICATION);
    furi_record_close(RECORD_STORAGE);
    furi_record_close(RECORD_BT);
    furi_stream_buffer_free(app->rx);
    furi_message_queue_free(app->queue);
    furi_mutex_free(app->mutex);
    free(app);
    return 0;
}
