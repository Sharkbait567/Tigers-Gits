// Meal Quest: gamified meal tracker for Flipper Zero (Momentum mntm-012 SDK).
// Beeps at three daily meal times while the app is open. Logging a meal makes
// the critter eat a fish or a squid, and feeds points, levels and a streak.

#include <furi.h>
#include <furi_hal.h>
#include <gui/gui.h>
#include <input/input.h>
#include <notification/notification_messages.h>
#include <storage/storage.h>
#include <flipper_format/flipper_format.h>

#include "sprites.h"

#define TAG "MealQuest"

#define DATA_ROOT EXT_PATH("apps_data")
#define DATA_DIR  EXT_PATH("apps_data/meal_quest")
#define DATA_FILE EXT_PATH("apps_data/meal_quest/state.txt")

#define MEAL_COUNT 3

// Game constants: adjust here.
#define POINTS_PER_MEAL  10
#define POINTS_PER_LEVEL 100
#define STREAK_GOAL      2 // meals logged in a day for the day to count (Health Hub: "aim for 2+")
#define SNOOZE_MINUTES   10
#define REPEAT_MS        60000 // re-beep interval while a reminder is unanswered
#define MAX_BEEPS        10

#define NO_SNOOZE 0xFFFF

typedef struct {
    const char* label;
    uint16_t hour;
    uint16_t minute;
} MealDef;

static const MealDef meals[MEAL_COUNT] = {
    {"M1", 11, 15},
    {"M2", 13, 0},
    {"M3", 19, 30},
};

typedef enum {
    MealPending = 0,
    MealAte = 1,
    MealSkipped = 2,
} MealStatus;

typedef struct {
    uint32_t points;
    uint32_t streak;
    uint32_t best;
    uint32_t day;
    uint32_t status[MEAL_COUNT];
    uint32_t next_squid;
} SaveData;

typedef struct {
    Gui* gui;
    ViewPort* view_port;
    FuriMessageQueue* queue;
    FuriMutex* mutex;
    NotificationApp* notif;
    Storage* storage;

    SaveData save;
    DateTime now;

    bool alerted[MEAL_COUNT];
    uint16_t snooze_until[MEAL_COUNT];
    int8_t ringing;
    uint32_t last_beep_tick;
    uint8_t beep_count;

    bool anim_on;
    uint32_t anim_start;
    bool anim_squid;
    bool anim_levelup;
    bool running;
} App;

// Three-note chirp plus vibration. Lights the backlight so the screen is visible.
static const NotificationSequence seq_meal_beep = {
    &message_force_speaker_volume_setting_1f,
    &message_display_backlight_on,
    &message_vibro_on,
    &message_note_c6,
    &message_delay_100,
    &message_note_e6,
    &message_delay_100,
    &message_note_g6,
    &message_delay_250,
    &message_sound_off,
    &message_vibro_off,
    NULL,
};

static uint32_t level_of(const App* app) {
    return 1 + app->save.points / POINTS_PER_LEVEL;
}

static uint32_t ate_count(const App* app) {
    uint32_t n = 0;
    for(size_t i = 0; i < MEAL_COUNT; i++) {
        if(app->save.status[i] == MealAte) n++;
    }
    return n;
}

static uint32_t day_index(const DateTime* dt) {
    DateTime copy = *dt;
    return datetime_datetime_to_timestamp(&copy) / 86400;
}

static uint16_t minute_of_day(const DateTime* dt) {
    return dt->hour * 60 + dt->minute;
}

static void save_state(App* app) {
    FlipperFormat* ff = flipper_format_file_alloc(app->storage);
    do {
        if(!flipper_format_file_open_always(ff, DATA_FILE)) break;
        if(!flipper_format_write_header_cstr(ff, "Meal Quest State", 1)) break;
        if(!flipper_format_write_uint32(ff, "Points", &app->save.points, 1)) break;
        if(!flipper_format_write_uint32(ff, "Streak", &app->save.streak, 1)) break;
        if(!flipper_format_write_uint32(ff, "Best", &app->save.best, 1)) break;
        if(!flipper_format_write_uint32(ff, "Day", &app->save.day, 1)) break;
        if(!flipper_format_write_uint32(ff, "Status", app->save.status, MEAL_COUNT)) break;
        if(!flipper_format_write_uint32(ff, "NextSquid", &app->save.next_squid, 1)) break;
    } while(false);
    flipper_format_free(ff);
}

static void load_state(App* app) {
    memset(&app->save, 0, sizeof(SaveData));
    FlipperFormat* ff = flipper_format_file_alloc(app->storage);
    FuriString* type = furi_string_alloc();
    do {
        if(!flipper_format_file_open_existing(ff, DATA_FILE)) break;
        uint32_t version = 0;
        if(!flipper_format_read_header(ff, type, &version)) break;
        if(furi_string_cmp_str(type, "Meal Quest State") != 0 || version != 1) break;
        flipper_format_read_uint32(ff, "Points", &app->save.points, 1);
        flipper_format_read_uint32(ff, "Streak", &app->save.streak, 1);
        flipper_format_read_uint32(ff, "Best", &app->save.best, 1);
        flipper_format_read_uint32(ff, "Day", &app->save.day, 1);
        flipper_format_read_uint32(ff, "Status", app->save.status, MEAL_COUNT);
        flipper_format_read_uint32(ff, "NextSquid", &app->save.next_squid, 1);
    } while(false);
    furi_string_free(type);
    flipper_format_free(ff);
}

// Meals whose time already passed when the app opens stay pending but do not beep.
static void init_alerted(App* app) {
    int now_min = minute_of_day(&app->now);
    for(size_t i = 0; i < MEAL_COUNT; i++) {
        int meal_min = meals[i].hour * 60 + meals[i].minute;
        app->alerted[i] = (now_min > meal_min + 1);
        app->snooze_until[i] = NO_SNOOZE;
    }
}

static void rollover(App* app) {
    uint32_t today = day_index(&app->now);
    if(app->save.day == today) return;

    if(app->save.day != 0 && today > app->save.day) {
        if(today - app->save.day == 1 && ate_count(app) >= STREAK_GOAL) {
            app->save.streak++;
            if(app->save.streak > app->save.best) app->save.best = app->save.streak;
        } else {
            app->save.streak = 0;
        }
    }
    for(size_t i = 0; i < MEAL_COUNT; i++) app->save.status[i] = MealPending;
    app->save.day = today;
    app->ringing = -1;
    init_alerted(app);
    save_state(app);
}

static void start_ring(App* app, int meal) {
    app->ringing = meal;
    app->beep_count = 1;
    app->last_beep_tick = furi_get_tick();
    notification_message(app->notif, &seq_meal_beep);
}

static void log_meal(App* app, int meal) {
    uint32_t level_before = level_of(app);
    app->save.status[meal] = MealAte;
    app->save.points += POINTS_PER_MEAL;
    app->anim_squid = (app->save.next_squid != 0);
    app->save.next_squid = app->anim_squid ? 0 : 1;
    app->anim_levelup = (level_of(app) > level_before);
    app->anim_on = true;
    app->anim_start = furi_get_tick();
    app->ringing = -1;
    save_state(app);
}

static void skip_meal(App* app, int meal) {
    app->save.status[meal] = MealSkipped;
    app->ringing = -1;
    save_state(app);
}

static void snooze_meal(App* app, int meal) {
    int until = minute_of_day(&app->now) + SNOOZE_MINUTES;
    app->snooze_until[meal] = (until > 1439) ? 1439 : until;
    app->ringing = -1;
}

static int first_pending(const App* app) {
    for(int i = 0; i < MEAL_COUNT; i++) {
        if(app->save.status[i] == MealPending) return i;
    }
    return -1;
}

static void tick(App* app) {
    furi_hal_rtc_get_datetime(&app->now);
    rollover(app);

    uint32_t tk = furi_get_tick();
    int now_min = minute_of_day(&app->now);

    if(app->ringing < 0) {
        for(int i = 0; i < MEAL_COUNT; i++) {
            if(app->save.status[i] != MealPending) continue;
            if(app->snooze_until[i] != NO_SNOOZE) {
                if(now_min >= app->snooze_until[i]) {
                    app->snooze_until[i] = NO_SNOOZE;
                    start_ring(app, i);
                    break;
                }
            } else if(!app->alerted[i]) {
                int meal_min = meals[i].hour * 60 + meals[i].minute;
                if(now_min >= meal_min) {
                    app->alerted[i] = true;
                    start_ring(app, i);
                    break;
                }
            }
        }
    } else if(tk - app->last_beep_tick >= REPEAT_MS) {
        if(app->beep_count < MAX_BEEPS) {
            app->beep_count++;
            app->last_beep_tick = tk;
            notification_message(app->notif, &seq_meal_beep);
        } else {
            app->ringing = -1; // give up beeping; the meal stays pending
        }
    }

    if(app->anim_on && (tk - app->anim_start) > 2800) app->anim_on = false;
}

static bool critter_mouth_open(const App* app, uint32_t tk) {
    if(app->anim_on) {
        uint32_t t = tk - app->anim_start;
        if(t < 1000) return true;
        if(t < 1300) return false;
        if(t < 1600) return true;
        if(t < 1900) return false;
        return false;
    }
    if(app->ringing >= 0) return ((tk / 400) % 2) == 0;
    return false;
}

static void draw_cb(Canvas* canvas, void* ctx) {
    App* app = ctx;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    uint32_t tk = furi_get_tick();
    char buf[48];

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    canvas_set_font(canvas, FontSecondary);

    // Top bar
    snprintf(buf, sizeof(buf), "%02u:%02u", app->now.hour, app->now.minute);
    canvas_draw_str(canvas, 2, 8, buf);
    snprintf(buf, sizeof(buf), "Lv %lu", level_of(app));
    canvas_draw_str_aligned(canvas, 126, 8, AlignRight, AlignBottom, buf);
    canvas_draw_line(canvas, 0, 10, 127, 10);

    // Critter
    canvas_draw_xbm(
        canvas,
        2,
        14,
        CRITTER_CLOSED_W,
        CRITTER_CLOSED_H,
        critter_mouth_open(app, tk) ? critter_open_bits : critter_closed_bits);

    // Incoming fish or squid
    if(app->anim_on) {
        uint32_t t = tk - app->anim_start;
        if(t < 1000) {
            int x = 118 - (int)((118 - 40) * t / 1000);
            if(app->anim_squid) {
                canvas_draw_xbm(canvas, x, 21, SQUID_W, SQUID_H, squid_bits);
            } else {
                canvas_draw_xbm(canvas, x, 24, FISH_W, FISH_H, fish_bits);
            }
        } else if(t < 2800) {
            canvas_draw_str(canvas, 58, 20, app->anim_levelup ? "LEVEL UP!" : "Yum!");
        }
    }

    // XP bar toward next level
    canvas_draw_frame(canvas, 2, 40, 40, 5);
    uint32_t into = app->save.points % POINTS_PER_LEVEL;
    canvas_draw_box(canvas, 3, 41, (into * 38) / POINTS_PER_LEVEL, 3);

    // Meal list
    for(int i = 0; i < MEAL_COUNT; i++) {
        const char* st = "  ";
        if(app->save.status[i] == MealAte)
            st = "OK";
        else if(app->save.status[i] == MealSkipped)
            st = "--";
        snprintf(buf, sizeof(buf), "%s %02u:%02u %s", meals[i].label, meals[i].hour, meals[i].minute, st);
        int y = 28 + i * 10;
        bool hot = (app->ringing == i) && (((tk / 500) % 2) == 0);
        if(hot) {
            canvas_draw_box(canvas, 54, y - 8, 74, 10);
            canvas_set_color(canvas, ColorWhite);
        }
        canvas_draw_str(canvas, 56, y, buf);
        canvas_set_color(canvas, ColorBlack);
    }

    // Points and streak
    uint32_t shown_streak = app->save.streak + (ate_count(app) >= STREAK_GOAL ? 1 : 0);
    snprintf(buf, sizeof(buf), "Pts %lu  Streak %lu", app->save.points, shown_streak);
    canvas_draw_str(canvas, 2, 54, buf);

    // Hint line
    canvas_draw_str(
        canvas,
        2,
        63,
        (app->ringing >= 0) ? "OK:ate  Left:snooze  Back:skip" : "OK:log meal   Back:exit");

    furi_mutex_release(app->mutex);
}

static void input_cb(InputEvent* event, void* ctx) {
    App* app = ctx;
    furi_message_queue_put(app->queue, event, 0);
}

int32_t meal_quest_app(void* p) {
    UNUSED(p);

    App* app = malloc(sizeof(App));
    memset(app, 0, sizeof(App));
    app->ringing = -1;
    app->running = true;
    app->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    app->queue = furi_message_queue_alloc(8, sizeof(InputEvent));
    app->storage = furi_record_open(RECORD_STORAGE);
    app->notif = furi_record_open(RECORD_NOTIFICATION);

    storage_simply_mkdir(app->storage, DATA_ROOT);
    storage_simply_mkdir(app->storage, DATA_DIR);
    load_state(app);
    furi_hal_rtc_get_datetime(&app->now);
    init_alerted(app);
    rollover(app);

    app->view_port = view_port_alloc();
    view_port_draw_callback_set(app->view_port, draw_cb, app);
    view_port_input_callback_set(app->view_port, input_cb, app);
    app->gui = furi_record_open(RECORD_GUI);
    gui_add_view_port(app->gui, app->view_port, GuiLayerFullscreen);

    while(app->running) {
        InputEvent ev;
        FuriStatus s = furi_message_queue_get(app->queue, &ev, 100);

        furi_mutex_acquire(app->mutex, FuriWaitForever);
        if(s == FuriStatusOk && ev.type == InputTypeShort) {
            if(app->ringing >= 0) {
                if(ev.key == InputKeyOk)
                    log_meal(app, app->ringing);
                else if(ev.key == InputKeyLeft)
                    snooze_meal(app, app->ringing);
                else if(ev.key == InputKeyBack)
                    skip_meal(app, app->ringing);
            } else if(ev.key == InputKeyOk) {
                int m = first_pending(app);
                if(m >= 0 && !app->anim_on) log_meal(app, m);
            } else if(ev.key == InputKeyBack) {
                app->running = false;
            }
        }
        tick(app);
        furi_mutex_release(app->mutex);
        view_port_update(app->view_port);
    }

    gui_remove_view_port(app->gui, app->view_port);
    view_port_free(app->view_port);
    furi_record_close(RECORD_GUI);
    furi_record_close(RECORD_NOTIFICATION);
    furi_record_close(RECORD_STORAGE);
    furi_message_queue_free(app->queue);
    furi_mutex_free(app->mutex);
    free(app);
    return 0;
}
