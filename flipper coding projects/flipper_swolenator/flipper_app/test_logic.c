#include <assert.h>
#include <stdio.h>
#include "sw_logic.h"

int main(void) {
    // Level table matches the Notion roadmap
    assert(ic_level_reps(0) == 10 && ic_level_km10(0) == 10);   // Floor
    assert(ic_level_reps(1) == 10 && ic_level_km10(1) == 10);   // 0.5
    assert(ic_level_reps(2) == 10 && ic_level_km10(2) == 10);   // L1
    assert(ic_level_reps(3) == 20 && ic_level_km10(3) == 20);   // L2
    assert(ic_level_reps(7) == 60 && ic_level_km10(7) == 60);   // L6
    assert(ic_level_reps(11) == 100 && ic_level_km10(11) == 100); // L10 Saitama
    // Bonus points
    assert(ic_hang_points(9) == 0 && ic_hang_points(10) == 1 && ic_hang_points(95) == 9);
    assert(ic_stretch_points(299) == 0 && ic_stretch_points(300) == 1 && ic_stretch_points(1200) == 4);
    // Streak
    uint8_t s = 0;
    s = ic_streak_update(s, 2, 2, true); assert(s == 1);
    s = ic_streak_update(s, 2, 2, true); assert(s == 2);
    s = ic_streak_update(s, 2, 2, true); assert(s == 3);
    s = ic_streak_update(s, 2, 3, true); assert(s == 1); // level changed: restarts
    s = ic_streak_update(s, 3, 3, false); assert(s == 0);

    // Interval engine: work 10, rest 5, 3 rounds. Expected total = 5 prep + 3*10 + 2*5 = 45 s
    IcInt t;
    ic_int_start(&t, 10, 5, 3);
    uint32_t total = 0, countdowns = 0, phases = 0; uint8_t ev = 0;
    int work_seen = 0, rest_seen = 0;
    IcPhase last = t.phase;
    while(t.phase != IcPhaseDone && total < 200000) {
        ev = ic_int_advance(&t, 50);
        total += 50;
        if(ev & IC_EV_COUNTDOWN) countdowns++;
        if(ev & IC_EV_PHASE) {
            phases++;
            if(t.phase == IcPhaseWork) work_seen++;
            if(t.phase == IcPhaseRest) rest_seen++;
        }
    }
    printf("total=%lu ms countdowns=%lu phases=%lu work=%d rest=%d round=%d\n",
        (unsigned long)total, (unsigned long)countdowns, (unsigned long)phases, work_seen, rest_seen, t.round);
    assert(total == 45000);
    assert(work_seen == 3 && rest_seen == 2 && t.round == 3);
    assert(ev & IC_EV_DONE);
    assert(countdowns == 3 * 6 - 0 || countdowns == 18); // 3 beeps per phase x 6 timed phases (prep, 3 work, 2 rest) = 18
    (void)last;

    // Zero rest: goes straight work->work
    ic_int_start(&t, 5, 0, 2); total = 0; rest_seen = 0;
    while(t.phase != IcPhaseDone && total < 100000) {
        ev = ic_int_advance(&t, 50); total += 50;
        if((ev & IC_EV_PHASE) && t.phase == IcPhaseRest) rest_seen++;
    }
    assert(rest_seen == 0 && total == 15000);

    // Pause holds time
    ic_int_start(&t, 10, 5, 1);
    t.paused = true; uint32_t r = t.remain_ms;
    for(int i = 0; i < 100; i++) ic_int_advance(&t, 50);
    assert(t.remain_ms == r);
    t.paused = false;
    // Skip jumps phase
    ic_int_skip(&t); assert(t.phase == IcPhaseWork && t.round == 1);
    ic_int_skip(&t); assert(t.phase == IcPhaseDone);
    // ---- step link ----
    char src; uint32_t cnt;
    assert(ic_parse_step_line("S,H,12345", &src, &cnt) && src == 'H' && cnt == 12345);
    assert(ic_parse_step_line("S,P,0", &src, &cnt) && src == 'P' && cnt == 0);
    assert(ic_parse_step_line("S,P,123456789", &src, &cnt) && cnt == 123456789);
    assert(!ic_parse_step_line("S,P,1234567890", &src, &cnt)); // too long
    assert(!ic_parse_step_line("S,X,5", &src, &cnt));
    assert(!ic_parse_step_line("S,H,", &src, &cnt));
    assert(!ic_parse_step_line("S,H,12a", &src, &cnt));
    assert(!ic_parse_step_line("hello", &src, &cnt));
    assert(!ic_parse_step_line("", &src, &cnt));
    IcSteps st; ic_steps_init(&st);
    assert(ic_steps_delta(&st) == 0);
    ic_steps_feed(&st, 'H', 5000);
    ic_steps_begin(&st); assert(ic_steps_delta(&st) == 0 && st.baseline == 5000);
    ic_steps_feed(&st, 'H', 5650); assert(ic_steps_delta(&st) == 650);
    assert(ic_steps_km10(650, false) == 5);   // 0.5 km walking
    assert(ic_steps_km10(1000, true) == 10);  // 1.0 km running
    assert(ic_steps_km10(1300, false) == 10); // 1.0 km walking
    ic_steps_feed(&st, 'P', 90000); // source switch rebaselines
    assert(ic_steps_delta(&st) == 0);
    ic_steps_feed(&st, 'P', 90100); assert(ic_steps_delta(&st) == 100);
    ic_steps_feed(&st, 'P', 20); assert(ic_steps_delta(&st) == 0); // counter reset, no underflow
    ic_steps_end(&st); assert(ic_steps_delta(&st) == 0);
    // begin before any value: baseline is taken from the first value that arrives
    IcSteps s2; ic_steps_init(&s2); ic_steps_begin(&s2);
    ic_steps_feed(&s2, 'H', 777); assert(ic_steps_delta(&s2) == 0);
    ic_steps_feed(&s2, 'H', 800); assert(ic_steps_delta(&s2) == 23);
    assert(ic_steps_km10(99999999, true) == 999);
    printf("ALL LOGIC TESTS PASSED\n");
    return 0;
}
