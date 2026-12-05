#pragma once
// Pure logic for Interval Clock: no Flipper APIs, so it can be unit tested on a PC.
#include <stdint.h>
#include <stdbool.h>

// ---------- OPM Workout Challenge levels (from the Notion "Progression Roadmap") ----------
// idx 0 = Floor Version, 1 = Level 0.5 (Transition), 2..11 = Level 1..10
#define IC_LEVEL_COUNT 12
#define IC_OPM_REST_MS 60000UL // "rest 60 sec between exercises" (Level 1 Tips)

static inline uint16_t ic_level_reps(uint8_t idx) {
    return (idx < 2) ? 10 : (uint16_t)(10 * (idx - 1));
}
// distance in tenths of a km
static inline uint16_t ic_level_km10(uint8_t idx) {
    return (idx < 2) ? 10 : (uint16_t)(10 * (idx - 1));
}
static inline const char* ic_level_name(uint8_t idx) {
    static const char* const n[IC_LEVEL_COUNT] = {
        "Floor", "0.5", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10"};
    return n[idx < IC_LEVEL_COUNT ? idx : 0];
}
static inline const char* ic_level_rank(uint8_t idx) {
    static const char* const r[IC_LEVEL_COUNT] = {
        "Floor Version", "Transition", "Rookie", "Beginner", "Novice", "Intermediate",
        "Advanced", "Expert", "Elite", "Hero", "S-Class", "Saitama"};
    return r[idx < IC_LEVEL_COUNT ? idx : 0];
}

// ---------- Bonus points (Notion "Bonus Points" table) ----------
static inline uint32_t ic_hang_points(uint32_t secs) { return secs / 10; } // 1 pt / 10 sec
static inline uint32_t ic_stretch_points(uint32_t secs) { return secs / 300; } // 1 pt / 5 min

// ---------- Level-up streak: 3 consecutive all-easy sessions at the same level ----------
#define IC_EASY_NEEDED 3
// Returns the new streak. streak_idx is the level the streak was earned at.
static inline uint8_t ic_streak_update(uint8_t streak, uint8_t streak_idx, uint8_t cur_idx, bool all_easy) {
    if(streak_idx != cur_idx) streak = 0;
    return all_easy ? (uint8_t)(streak + 1) : 0;
}

// ---------- Interval engine ----------
typedef enum { IcPhasePrep, IcPhaseWork, IcPhaseRest, IcPhaseDone } IcPhase;

#define IC_EV_COUNTDOWN 1 // a 3-2-1 beep is due
#define IC_EV_PHASE 2 // phase just changed
#define IC_EV_DONE 4 // whole workout finished

typedef struct {
    uint16_t work_s, rest_s, prep_s;
    uint8_t rounds;
    uint8_t round; // 1-based
    IcPhase phase;
    uint32_t remain_ms;
    uint8_t last_sec;
    bool paused;
} IcInt;

static inline void ic_int_set_phase(IcInt* s, IcPhase p, uint32_t ms) {
    s->phase = p;
    s->remain_ms = ms;
    s->last_sec = 255;
}

static inline void ic_int_start(IcInt* s, uint16_t work_s, uint16_t rest_s, uint8_t rounds) {
    s->work_s = work_s;
    s->rest_s = rest_s;
    s->prep_s = 5;
    s->rounds = rounds;
    s->round = 0;
    s->paused = false;
    ic_int_set_phase(s, IcPhasePrep, (uint32_t)s->prep_s * 1000UL);
}

static inline uint8_t ic_int_advance(IcInt* s, uint32_t dt_ms) {
    uint8_t ev = 0;
    if(s->paused || s->phase == IcPhaseDone) return 0;
    if(dt_ms < s->remain_ms) {
        s->remain_ms -= dt_ms;
        uint32_t sec = (s->remain_ms + 999) / 1000;
        if(sec >= 1 && sec <= 3 && sec != s->last_sec) {
            s->last_sec = (uint8_t)sec;
            ev |= IC_EV_COUNTDOWN;
        }
        return ev;
    }
    // current phase over
    ev |= IC_EV_PHASE;
    switch(s->phase) {
    case IcPhasePrep:
        s->round = 1;
        ic_int_set_phase(s, IcPhaseWork, (uint32_t)s->work_s * 1000UL);
        break;
    case IcPhaseWork:
        if(s->round >= s->rounds) {
            ic_int_set_phase(s, IcPhaseDone, 0);
            ev |= IC_EV_DONE;
        } else if(s->rest_s > 0) {
            ic_int_set_phase(s, IcPhaseRest, (uint32_t)s->rest_s * 1000UL);
        } else {
            s->round++;
            ic_int_set_phase(s, IcPhaseWork, (uint32_t)s->work_s * 1000UL);
        }
        break;
    case IcPhaseRest:
        s->round++;
        ic_int_set_phase(s, IcPhaseWork, (uint32_t)s->work_s * 1000UL);
        break;
    default:
        break;
    }
    return ev;
}

// Skip to the end of the current phase.
static inline uint8_t ic_int_skip(IcInt* s) {
    s->remain_ms = 0;
    bool was = s->paused;
    s->paused = false;
    uint8_t ev = ic_int_advance(s, 1);
    s->paused = was;
    return ev;
}

// ---------- Phone step link (Flipper Swolenator) ----------
// Phone -> Flipper, ASCII lines over the BLE serial profile:  S,<src>,<count>\n
//   src = H (Health Connect: watch steps today)  or  P (phone step sensor: steps since boot)
// The Flipper never trusts absolute values: it takes a baseline when the run stage starts and
// reports the difference. Steps per km are the figures from the OPM page (walk 1300, run 1000).
#define IC_STEPS_PER_KM_WALK 1300UL
#define IC_STEPS_PER_KM_RUN 1000UL

typedef struct {
    bool have; // at least one value received
    char src;
    uint32_t latest;
    bool tracking; // a run stage is active
    bool base_set;
    uint32_t baseline;
} IcSteps;

static inline void ic_steps_init(IcSteps* s) {
    s->have = false;
    s->src = '?';
    s->latest = 0;
    s->tracking = false;
    s->base_set = false;
    s->baseline = 0;
}

static inline void ic_steps_feed(IcSteps* s, char src, uint32_t count) {
    if(s->have && s->src != src) s->base_set = false; // source switched: counters are not comparable
    s->have = true;
    s->src = src;
    s->latest = count;
    if(s->tracking && !s->base_set) {
        s->baseline = count;
        s->base_set = true;
    }
    if(s->base_set && count < s->baseline) s->baseline = count; // counter reset (reboot, new day)
}

static inline void ic_steps_begin(IcSteps* s) {
    s->tracking = true;
    s->base_set = s->have;
    s->baseline = s->latest;
}

static inline void ic_steps_end(IcSteps* s) {
    s->tracking = false;
}

static inline uint32_t ic_steps_delta(const IcSteps* s) {
    return (s->tracking && s->base_set) ? s->latest - s->baseline : 0;
}

// tenths of a km for a step count
static inline uint16_t ic_steps_km10(uint32_t steps, bool run) {
    uint32_t v = steps * 10UL / (run ? IC_STEPS_PER_KM_RUN : IC_STEPS_PER_KM_WALK);
    return (uint16_t)(v > 999 ? 999 : v);
}

// Parse one line (no newline): "S,H,12345". Returns false for anything else.
static inline bool ic_parse_step_line(const char* line, char* src, uint32_t* count) {
    if(!line || line[0] != 'S' || line[1] != ',') return false;
    char s = line[2];
    if((s != 'H' && s != 'P') || line[3] != ',') return false;
    const char* p = line + 4;
    uint32_t v = 0;
    int digits = 0;
    while(*p >= '0' && *p <= '9') {
        if(++digits > 9) return false;
        v = v * 10 + (uint32_t)(*p - '0');
        p++;
    }
    if(digits == 0 || *p != '\0') return false;
    *src = s;
    *count = v;
    return true;
}
