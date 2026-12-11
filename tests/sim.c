/*
 * Controller simulation: compiles the daemon with fake sensors, a fake kext
 * and a simulated clock, drives it through load scenarios on a simple
 * thermal model of a 16" MacBook Pro 2019 (i9-9980HK), and checks how often
 * Turbo is switched.
 *
 *   make test            (or: make build/sim && build/sim [-v] [scenario])
 *
 * Thermal model (calibrated to measurements on the target machine):
 *   die  = sink + 0.45 * power             (fast: follows power immediately)
 *   sink -> 45 + 0.45 * power, tau 60 s    (heatsink / heatpipes, slow)
 *   power: idle 5 W | moderate 22 W (Turbo OFF) / 45 W (ON)
 *          heavy 44 W (OFF) / 80 W (ON)  -> heavy OFF settles at ~85C,
 *          heavy ON is capped at Tjmax 100C
 *   fans:  follow the heatsink, reaching 100% at the heavy Turbo-OFF steady
 *          state as measured (tau 30 s), or stuck at 100% (external display)
 */
#define SIM 1
#include <stdint.h>
static double sim_now;
static unsigned sim_sleep(unsigned s) {
    sim_now += s;
    return 0;
}
#define sleep(x) sim_sleep(x)
#include <stdbool.h>
#include <stddef.h>
/* Fakes for the platform functions the daemon leaves out under SIM. */
static double now_sec(void);
static int hw_turbo(void);
static bool kext_is_loaded(void);
static bool loaded_dtb_kext(char *id, size_t idlen, char *path, size_t pathlen);
static int run(const char *const argv[]);
static bool path_exists(const char *p);
static bool smc_ensure(void);
static bool read_temp(double *out, const char **key_used);
static bool read_fan_pct(double *out);
static bool read_power(double *out);
#include "../src/mac-turbo-thermostatd.c"
#undef sleep

/* ------------------------------------------------------------- fakes */

static bool sim_kext;              /* kext loaded */
static bool sim_msr_off;           /* IA32_MISC_ENABLE[38] */
static int sim_load_fail_until;    /* kext loads fail before this time */
static bool sim_sensor_fail;
static double sim_temp, sim_fan, sim_power;
static lpm_t sim_lpm;              /* pmset lowpowermode per power source */
static double sim_pmset_fail_until; /* pmset fails before this time */
static double sim_batt_fail_until;  /* only 'pmset -b' fails before this time */
static bool sim_lpm_unsupported;    /* no lowpowermode setting at all */
static int sim_lpm_writes;         /* pmset calls that changed something */
static int sim_kext_loads;

static double now_sec(void) { return sim_now; }
static int hw_turbo(void) { return sim_msr_off ? 0 : 1; }
static bool kext_is_loaded(void) { return sim_kext; }
static bool loaded_dtb_kext(char *id, size_t idlen, char *path, size_t pathlen) {
    (void)id, (void)idlen, (void)path, (void)pathlen;
    return false;
}
static bool path_exists(const char *p) {
    (void)p;
    return true;
}
static int run(const char *const argv[]) {
    bool load = strstr(argv[0], "kextutil") || (strstr(argv[0], "kmutil") && !strcmp(argv[1], "load"));
    if (load) {
        if (sim_now < sim_load_fail_until) return 1;
        if (!sim_kext) sim_kext_loads++;
        sim_kext = true;
        sim_msr_off = true;
    } else {
        sim_kext = false;
        sim_msr_off = false;
    }
    return 0;
}
static bool read_temp(double *out, const char **key_used) {
    if (sim_sensor_fail) return false;
    *out = sim_temp;
    *key_used = "SIMT";
    return true;
}
static bool read_fan_pct(double *out) {
    *out = sim_fan;
    return true;
}
static bool read_power(double *out) {
    *out = sim_power;
    return true;
}
static bool smc_ensure(void) { return true; }
static int lpm_read(lpm_t *v) {
    if (sim_now < sim_pmset_fail_until) return -1;
    if (sim_lpm_unsupported) return 0;
    *v = sim_lpm;
    return 1;
}
static bool lpm_write(const lpm_t *v) {
    if (sim_now < sim_pmset_fail_until) return false;
    lpm_t before = sim_lpm;
    if (v->ac >= 0 && sim_lpm.ac >= 0) sim_lpm.ac = v->ac;
    bool batt_fail = v->battery >= 0 && sim_now < sim_batt_fail_until; /* the other sources still apply */
    if (v->battery >= 0 && sim_lpm.battery >= 0 && !batt_fail) sim_lpm.battery = v->battery;
    if (v->ups >= 0 && sim_lpm.ups >= 0) sim_lpm.ups = v->ups;
    if (memcmp(&before, &sim_lpm, sizeof before)) sim_lpm_writes++;
    return !batt_fail;
}
static int lpm_active(void) { return sim_lpm.ac == 1; } /* on AC power */
static int lpm_cap_mhz(void) { return 2600; }
static bool lpm_is(int ac, int battery) { return sim_lpm.ac == ac && sim_lpm.battery == battery; }
static bool lpm_saved_is(int ac, int battery) {
    lpm_t v;
    return lpm_state_load(&v) && v.ac == ac && v.battery == battery;
}
static bool lpm_saved_none(void) { return access(g_lpm_state_path, F_OK) != 0; }

/* ------------------------------------------------------------- model */

enum load { IDLE, MODERATE, HEAVY, FLAPPY };

typedef struct {
    const char *name;
    const char *what;
    double duration;
    bool fans_stuck;
    enum load (*load_at)(double t);
    void (*event)(double t); /* optional per-second hook */
    /* expectations */
    int max_switches;            /* total ON/OFF changes after startup */
    bool (*check)(char *why, size_t n);
    void (*setup)(void); /* optional, before the daemon starts */
} scenario_t;

static double sink = 50, fan = 0;
static uint32_t rng = 12345;
static double noise(void) {
    rng = rng * 1664525u + 1013904223u;
    return ((rng >> 8) / 16777216.0 - 0.5) * 3.0; /* +-1.5 C */
}

static void physics_step(enum load l, bool fans_stuck) {
    bool turbo = !sim_msr_off;
    /* FLAPPY: hot with Turbo (60 W -> ~99C), cool without (18 W -> ~61C):
     * the worst case for oscillation. */
    double p = l == IDLE       ? 5
               : l == MODERATE ? (turbo ? 45 : 22)
               : l == FLAPPY   ? (turbo ? 60 : 18)
                               : (turbo ? 80 : 44);
    double target_sink = 45 + 0.45 * p;
    sink += (target_sink - sink) * (1 - exp(-1.0 / 60));
    double die = sink + 0.45 * p;
    if (die > 100) die = 100; /* Tjmax: the CPU throttles itself */
    double target_fan = fans_stuck ? 100 : fmin(100, fmax(0, (sink - 50) * 7));
    fan += (target_fan - fan) * (1 - exp(-1.0 / 30));
    sim_temp = die + noise();
    sim_fan = fan;
    sim_power = p + noise() / 2;
}

/* Switch log for checks. */
#define MAXSW 4096
static struct { double t; bool on; const char *why; } sw[MAXSW];
static int nsw;

static const char *reason_of_first(bool on, double after) {
    for (int i = 0; i < nsw; i++)
        if (sw[i].on == on && sw[i].t >= after) return sw[i].why ? sw[i].why : "";
    return "";
}

static void reset_world(void) {
    memset(&S, 0, sizeof S);
    sim_now = 0;
    sim_kext = false;
    sim_msr_off = false;
    sim_load_fail_until = 0;
    sim_sensor_fail = false;
    sink = 50;
    fan = 0;
    rng = 12345;
    nsw = 0;
    g_last_reason = "";
    cfg_defaults(&g_cfg);
    g_cfg_fallback = false;
    sim_lpm = (lpm_t){0, 0, -1};
    sim_pmset_fail_until = 0;
    sim_batt_fail_until = 0;
    sim_lpm_unsupported = false;
    g_bundle_id[0] = 0;
    sim_lpm_writes = 0;
    sim_kext_loads = 0;
    unlink(g_lpm_state_path);
}

static double first_switch(bool on, double after) {
    for (int i = 0; i < nsw; i++)
        if (sw[i].on == on && sw[i].t >= after) return sw[i].t;
    return -1;
}
static int switches_between(double a, double b) {
    int n = 0;
    for (int i = 0; i < nsw; i++)
        if (sw[i].t >= a && sw[i].t < b) n++;
    return n;
}
static bool on_at(double t) { /* state at time t */
    bool on = false;
    for (int i = 0; i < nsw && sw[i].t <= t; i++) on = sw[i].on;
    return on;
}

/* ---------------------------------------------------------- scenarios */

static enum load l_idle(double t) { (void)t; return IDLE; }
static enum load l_heavy_block(double t) { return t >= 600 && t < 2400 ? HEAVY : IDLE; }
static enum load l_bursty(double t) {
    if (t < 600) return IDLE;
    return fmod(t - 600, 120) < 30 ? HEAVY : IDLE; /* 30 s build every 2 min */
}
static enum load l_moderate(double t) { return t >= 600 && t < 4200 ? MODERATE : IDLE; }
static enum load l_spike_after_on(double t) { return t >= 305 ? HEAVY : IDLE; } /* Turbo goes ON at 300 */
static enum load l_heavy_long(double t) { return t >= 600 ? HEAVY : IDLE; }
static enum load l_flappy(double t) { return t >= 600 && t < 4200 ? FLAPPY : IDLE; }

static void ev_flaky_sensor(double t) { sim_sensor_fail = t >= 600 && fmod(t, 10) == 0; } /* 1 bad read / 10 s */
static void ev_mode_switch(double t) {
    if (t == 0) g_cfg.mode = MODE_OFF; /* start in mode=off */
    if (t == 100) {                       /* user turns Turbo ON by hand (another app) */
        sim_kext = false;
        sim_msr_off = false;
    }
    if (t == 200) { /* config edited to mode=auto + SIGHUP */
        g_cfg.mode = MODE_AUTO;
        on_reload(MODE_OFF);
    }
}
static void ev_crit_setup(double t) {
    if (t == 0) g_cfg.min_on = 600; /* only rule C may switch soon after ON */
}

static void ev_manual(double t) {
    /* User turns Turbo OFF by hand (another app) at t=1200. */
    if (t == 1200) {
        sim_kext = true;
        sim_msr_off = true;
    }
}
static void ev_sensor_fail(double t) { sim_sensor_fail = t >= 1200 && t < 1500; }
static void ev_msr_reset(double t) {
    if (t == 3000) sim_msr_off = false; /* firmware reset the MSR; kext still loaded */
}

static bool ck_idle(char *why, size_t n) {
    double on = first_switch(true, 0);
    snprintf(why, n, "first ON at %.0fs (want 300..420: min_off 300 then conditions hold)", on);
    return on >= 300 && on <= 420;
}
static bool ck_heavy(char *why, size_t n) {
    double off = first_switch(false, 600), on = first_switch(true, 2400);
    int during = switches_between(600, 2400);
    snprintf(why, n, "OFF %.0fs after heavy load started, %d switches during the 30 min load (want 1), ON %.0fs after "
             "load ended", off - 600, during, on - 2400);
    return off > 600 && off - 600 <= 120 && during == 1 && on > 2400 && on - 2400 <= 900;
}
static bool ck_bursty(char *why, size_t n) {
    int during = switches_between(600, 3000);
    double on_time = 0;
    for (double t = 600; t < 3000; t += 1) on_time += on_at(t);
    snprintf(why, n, "%d switches in 40 min of 30 s bursts, Turbo ON %.0f%% of the time", during,
             100 * on_time / 2400);
    return during <= 2;
}
static bool ck_moderate(char *why, size_t n) {
    int during = switches_between(600, 4200);
    double on_time = 0;
    for (double t = 600; t < 4200; t += 1) on_time += on_at(t);
    snprintf(why, n, "%d switches in 60 min (want <= 2), Turbo ON %.0f%%, back ON %.0fs after load", during,
             100 * on_time / 3600, first_switch(true, 4200) - 4200);
    return during <= 2 && first_switch(true, 4200) > 0;
}
static bool ck_stuck_idle(char *why, size_t n) {
    double on = first_switch(true, 0);
    snprintf(why, n, "fans stuck at 100%%: first ON at %.0fs (want <= 420 via the idle rule)", on);
    return on > 0 && on <= 420;
}
static bool ck_stuck_heavy(char *why, size_t n) {
    double off = first_switch(false, 600), on = first_switch(true, 2400);
    int during = switches_between(600, 2400);
    snprintf(why, n, "fans stuck: OFF +%.0fs, %d switches during load, ON again %.0fs after load", off - 600, during,
             on - 2400);
    return off > 0 && during == 1 && on > 2400 && on - 2400 <= 900;
}
static bool ck_manual(char *why, size_t n) {
    double on = first_switch(true, 1201);
    snprintf(why, n, "manual OFF at 1200s; auto turned ON again at %.0fs (want >= 3000: manual_hold 1800)", on);
    return on >= 3000 && sim_kext == false;
}
static bool ck_sensor(char *why, size_t n) {
    double off = first_switch(false, 1200), on = first_switch(true, 1500);
    snprintf(why, n, "sensors lost at 1200s: OFF at %.0fs (want <= 1210); recovered at 1500s: ON at %.0fs", off, on);
    return off >= 1200 && off <= 1210 && on > 1500;
}
static bool ck_msr(char *why, size_t n) {
    snprintf(why, n, "MSR reset at 3000s under load with Turbo OFF; bit set again within 4 s");
    return true; /* the timing is checked in run_scenario */
}
static bool ck_bootfail(char *why, size_t n) {
    snprintf(why, n, "kext loads fail for 400 s: retried as own failure (manual pause %s), kext loaded at end: %s",
             S.manual_until > 0 ? "WRONGLY set" : "not set", sim_kext ? "yes" : "no");
    return S.manual_until <= 0 && first_switch(false, 0) < 0 && (sim_kext || S.turbo_on);
}
static bool ck_crit(char *why, size_t n) {
    double off = first_switch(false, 305);
    const char *rs = reason_of_first(false, 305);
    snprintf(why, n, "min_on 600 s: OFF at %.0fs by '%s' (want 'critical temperature' within ~90 s of the load)", off,
             rs);
    return off > 305 && off - 305 <= 90 && !strcmp(rs, "critical temperature");
}
static bool ck_flaky(char *why, size_t n) {
    double off = first_switch(false, 600);
    snprintf(why, n, "1 failed read every 10 s under heavy load: OFF %.0fs after load start (want <= 120)", off - 600);
    return off > 600 && off - 600 <= 120;
}
static bool ck_mode_switch(char *why, size_t n) {
    double off = first_switch(false, 600), on = first_switch(true, 2400);
    snprintf(why, n, "mode off + manual ON, then auto via SIGHUP: OFF by '%s' %.0fs into load, ON again %.0fs after it",
             reason_of_first(false, 600), off - 600, on - 2400);
    return off > 600 && off - 600 <= 120 && on > 2400 && on - 2400 <= 900;
}
static bool ck_moderate_stuck(char *why, size_t n) {
    int during = switches_between(600, 4200);
    snprintf(why, n, "fans stuck 100%%, moderate load: %d switches in 60 min (want <= 2), back ON %.0fs after load", during,
             first_switch(true, 4200) - 4200);
    return during <= 2 && first_switch(true, 4200) > 0;
}

static bool ck_spike(char *why, size_t n) {
    double on = first_switch(true, 0), off = first_switch(false, 305);
    snprintf(why, n, "ON at %.0fs, heavy load at 305s, OFF at %.0fs by '%s' (min_on 60 s)", on, off,
             reason_of_first(false, 305));
    return on == 300 && off > 305 && off - 305 <= 75;
}
static bool ck_flappy(char *why, size_t n) {
    int during = switches_between(600, 4200);
    double on_time = 0;
    for (double t = 600; t < 4200; t += 1) on_time += on_at(t);
    snprintf(why, n, "%d switches in 60 min (want <= 8 thanks to back-off), Turbo ON %.0f%%", during,
             100 * on_time / 3600);
    return during <= 8;
}

/* ---- mode=lpm ---- */
static void reload_to(int m) {
    int was = g_cfg.mode;
    g_cfg.mode = m;
    on_reload(was);
}
static bool lpm_ok_mid; /* condition sampled during the run */
static void su_lpm(void) { /* config says lpm; user had Low Power Mode on battery only */
    g_cfg.mode = MODE_LPM;
    sim_lpm = (lpm_t){0, 1, -1};
    lpm_ok_mid = true;
}
static void ev_lpm(double t) {
    if (t == 1) lpm_ok_mid = lpm_is(1, 1) && lpm_saved_is(0, 1) && !sim_kext;
    if (t == 500) on_wake();
}
static bool ck_lpm(char *why, size_t n) {
    snprintf(why, n, "on at start, saved (AC off, battery on): %s; kext loads %d (want 0); pmset changes %d (want 1)",
             lpm_ok_mid ? "yes" : "NO", sim_kext_loads, sim_lpm_writes);
    return lpm_ok_mid && sim_kext_loads == 0 && sim_lpm_writes == 1 && lpm_is(1, 1);
}
static void ev_lpm_manual(double t) {
    if (t == 600) sim_lpm = (lpm_t){0, 0, -1}; /* user turns it off in System Settings */
    if (t == 1799) lpm_ok_mid = lpm_is(0, 0);  /* not turned on again */
    if (t == 1800) reload_to(MODE_OFF);
}
static bool ck_lpm_manual(char *why, size_t n) {
    snprintf(why, n, "user turned it off at 600 s: left off %s; after lpm->off: kept off %s, saved file gone %s, Turbo OFF %s",
             lpm_ok_mid ? "yes" : "NO", lpm_is(0, 0) ? "yes" : "NO", lpm_saved_none() ? "yes" : "NO",
             sim_kext ? "yes" : "NO");
    return lpm_ok_mid && lpm_is(0, 0) && lpm_saved_none() && sim_kext && sim_lpm_writes == 1;
}
static void ev_lpm_to_auto(double t) {
    if (t == 600) {
        reload_to(MODE_AUTO);
        lpm_ok_mid = lpm_is(0, 1) && lpm_saved_none() && sim_kext;
    }
}
static bool ck_lpm_to_auto(char *why, size_t n) {
    double on = first_switch(true, 2400);
    snprintf(why, n, "lpm->auto at 600 s: Turbo OFF and (AC off, battery on) restored %s; ON %.0fs after the load",
             lpm_ok_mid ? "yes" : "NO", on - 2400);
    return lpm_ok_mid && on > 2400 && on - 2400 <= 900 && switches_between(601, 2400) == 0;
}
static void ev_auto_to_lpm(double t) {
    if (t == 100) { /* Turbo still OFF from boot: kext loaded */
        bool before = sim_kext;
        reload_to(MODE_LPM);
        lpm_ok_mid = before && lpm_is(1, 1) && lpm_saved_is(0, 0) && !sim_kext;
    }
    if (t == 1500) on_wake();
}
static bool ck_auto_to_lpm(char *why, size_t n) {
    snprintf(why, n, "auto->lpm at 100 s with the kext loaded: on, saved, kext unloaded %s; still unloaded after wake %s",
             lpm_ok_mid ? "yes" : "NO", !sim_kext ? "yes" : "NO");
    return lpm_ok_mid && !sim_kext && lpm_is(1, 1) && sim_kext_loads == 1;
}
static void su_lpm_kext(void) { /* restart into lpm while the kext is loaded (install --mode lpm over auto) */
    su_lpm();
    sim_kext = sim_msr_off = true;
}
static bool ck_lpm_kext(char *why, size_t n) {
    snprintf(why, n, "start in lpm with the kext loaded: unloaded %s, Low Power Mode on %s", !sim_kext ? "yes" : "NO",
             lpm_is(1, 1) ? "yes" : "NO");
    return !sim_kext && lpm_is(1, 1) && sim_kext_loads == 0;
}
static void su_lpm_both_off(void) { /* user had Low Power Mode off everywhere */
    su_lpm();
    sim_lpm = (lpm_t){0, 0, -1};
}
static void ev_partial_leave(double t) {
    if (t == 300) {
        sim_batt_fail_until = 400; /* 'pmset -b' fails for a while */
        reload_to(MODE_OFF);
        lpm_ok_mid = lpm_is(0, 1) && !lpm_saved_none(); /* AC back, battery still on, file kept */
    }
}
static bool ck_partial_leave(char *why, size_t n) {
    snprintf(why, n, "lpm->off while battery writes fail 100 s: half-done state kept for retry %s; end (both off) %s, file gone %s",
             lpm_ok_mid ? "yes" : "NO", lpm_is(0, 0) ? "yes" : "NO", lpm_saved_none() ? "yes" : "NO");
    return lpm_ok_mid && lpm_is(0, 0) && lpm_saved_none() && sim_kext;
}
static void su_partial_enter(void) {
    g_cfg.mode = MODE_LPM;
    sim_lpm = (lpm_t){0, 0, -1};
    sim_batt_fail_until = 200; /* enter only gets AC on */
}
static void ev_partial_enter(double t) {
    if (t == 100) reload_to(MODE_AUTO);
}
static bool ck_partial_enter(char *why, size_t n) {
    snprintf(why, n, "lpm half on (battery write failing), then auto: original (both off) back %s, file gone %s",
             lpm_is(0, 0) ? "yes" : "NO", lpm_saved_none() ? "yes" : "NO");
    return lpm_is(0, 0) && lpm_saved_none();
}
static void ev_leave_kext_fail(double t) {
    if (t == 300) {
        sim_load_fail_until = 900; /* Turbo cannot be turned OFF until 900 s */
        reload_to(MODE_OFF);
    }
    if (t == 899) lpm_ok_mid = lpm_is(1, 1) && !lpm_saved_none() && !sim_kext;
}
static bool ck_leave_kext_fail(char *why, size_t n) {
    snprintf(why, n, "lpm->off while the kext fails to load: Low Power Mode kept meanwhile %s; once Turbo OFF, restored %s",
             lpm_ok_mid ? "yes" : "NO", lpm_is(0, 1) && sim_kext ? "yes" : "NO");
    return lpm_ok_mid && lpm_is(0, 1) && sim_kext && lpm_saved_none();
}
static void su_unsupported(void) {
    g_cfg.mode = MODE_LPM;
    sim_lpm_unsupported = true;
    strlcpy(g_bundle_id, "sim.DisableTurboBoost", sizeof g_bundle_id);
}
static bool ck_unsupported(char *why, size_t n) {
    snprintf(why, n, "mode=lpm without a lowpowermode setting, kext known: Turbo kept OFF with the kext %s",
             sim_kext ? "yes" : "NO");
    return sim_kext && sim_lpm_writes == 0;
}
static void su_leftover(void) { /* rebooted after the config went from lpm back to auto */
    lpm_t saved = {0, 1, -1};
    lpm_state_save(&saved);
    sim_lpm = (lpm_t){1, 1, -1};
}
static bool ck_leftover(char *why, size_t n) {
    snprintf(why, n, "saved setting from an earlier mode=lpm put back at start %s, file gone %s",
             lpm_is(0, 1) ? "yes" : "NO", lpm_saved_none() ? "yes" : "NO");
    return lpm_is(0, 1) && lpm_saved_none() && first_switch(true, 0) > 0;
}
static void su_pmset_fail(void) {
    su_lpm();
    sim_pmset_fail_until = 100;
}
static bool ck_pmset_fail(char *why, size_t n) {
    snprintf(why, n, "pmset fails for 100 s: on afterwards %s, saved (AC off, battery on) %s",
             lpm_is(1, 1) ? "yes" : "NO", lpm_saved_is(0, 1) ? "yes" : "NO");
    return lpm_is(1, 1) && lpm_saved_is(0, 1) && !sim_kext;
}
static void su_fallback(void) { /* config broken at boot while Low Power Mode is ours */
    su_leftover();
    g_cfg.mode = MODE_OFF;
    g_cfg_fallback = true;
}
static void ev_fallback_fixed(double t) {
    if (t == 300) reload_to(MODE_AUTO); /* file fixed + SIGHUP */
}
static void ev_fallback_fixed_off(double t) {
    if (t == 300) reload_to(MODE_OFF);
}
static bool ck_fallback_fixed(char *why, size_t n) {
    snprintf(why, n, "invalid config at start, fixed + SIGHUP at 300 s: (AC off, battery on) restored %s, file gone %s",
             lpm_is(0, 1) ? "yes" : "NO", lpm_saved_none() ? "yes" : "NO");
    return lpm_is(0, 1) && lpm_saved_none();
}
static bool ck_fallback(char *why, size_t n) {
    snprintf(why, n, "invalid config at start: Turbo OFF %s, Low Power Mode and saved file kept %s", sim_kext ? "yes" : "NO",
             lpm_is(1, 1) && lpm_saved_is(0, 1) ? "yes" : "NO");
    return sim_kext && lpm_is(1, 1) && lpm_saved_is(0, 1);
}

static scenario_t SCEN[] = {
    {"idle", "30 min idle after boot", 1800, false, l_idle, NULL, 1, ck_idle, NULL},
    {"heavy", "10 min idle, 30 min heavy, 20 min idle", 3600, false, l_heavy_block, NULL, 3, ck_heavy, NULL},
    {"bursty", "10 min idle, then 30 s heavy every 2 min for 40 min", 3000, false, l_bursty, NULL, 3, ck_bursty, NULL},
    {"moderate", "10 min idle, 60 min moderate load (ON 45 W / OFF 22 W)", 4800, false, l_moderate, NULL, 6,
     ck_moderate, NULL},
    {"stuck-idle", "fans stuck at 100% (external display), idle", 1800, true, l_idle, NULL, 1, ck_stuck_idle, NULL},
    {"stuck-heavy", "fans stuck at 100%, heavy block", 3600, true, l_heavy_block, NULL, 3, ck_stuck_heavy, NULL},
    {"manual", "user turns Turbo OFF by hand at 20 min", 3600, false, l_idle, ev_manual, 3, ck_manual, NULL},
    {"sensor", "SMC temperature unreadable 1200..1500 s", 2400, false, l_idle, ev_sensor_fail, 3, ck_sensor, NULL},
    {"msr-reset", "firmware resets the MSR while Turbo should be OFF", 3600, false, l_heavy_long, ev_msr_reset, 4,
     ck_msr, NULL},
    {"spike", "heavy load 5 s after Turbo turned ON", 1800, false, l_spike_after_on, NULL, 2, ck_spike, NULL},
    {"flappy", "60 min load: hot with Turbo (60 W), cool without (18 W)", 4800, false, l_flappy, NULL, 12,
     ck_flappy, NULL},
    {"bootfail", "kext load fails for the first 400 s", 1200, false, l_heavy_block, NULL, 3, ck_bootfail, NULL},
    {"critical", "heavy load right after ON with min_on 600 s: only rule C", 1200, false, l_spike_after_on,
     ev_crit_setup, 2, ck_crit, NULL},
    {"flaky-sensor", "one failed temperature read every 10 s under heavy load", 3600, false, l_heavy_block,
     ev_flaky_sensor, 3, ck_flaky, NULL},
    {"mode-switch", "mode=off, manual ON, then mode=auto via SIGHUP, heavy block", 3600, false, l_heavy_block,
     ev_mode_switch, 3, ck_mode_switch, NULL},
    {"moderate-stuck", "fans stuck at 100%, 60 min moderate load", 4800, true, l_moderate, NULL, 4,
     ck_moderate_stuck, NULL},
    {"lpm", "mode=lpm: Low Power Mode on once, kext untouched, heavy block", 3600, false, l_heavy_block, ev_lpm, 0,
     ck_lpm, su_lpm},
    {"lpm-manual", "mode=lpm, user turns it off, then mode=off via SIGHUP", 2400, false, l_idle, ev_lpm_manual, 1,
     ck_lpm_manual, su_lpm},
    {"lpm-to-auto", "mode=lpm, then mode=auto via SIGHUP at 600 s, heavy block", 3600, false, l_heavy_block,
     ev_lpm_to_auto, 2, ck_lpm_to_auto, su_lpm},
    {"auto-to-lpm", "mode=auto, then mode=lpm via SIGHUP at 1200 s, then a wake", 1800, false, l_idle,
     ev_auto_to_lpm, 1, ck_auto_to_lpm, NULL},
    {"lpm-leftover", "mode=auto start with Low Power Mode left on by an earlier lpm", 1200, false, l_idle, NULL, 1,
     ck_leftover, su_leftover},
    {"lpm-pmset-fail", "mode=lpm while pmset fails for the first 100 s", 600, false, l_idle, NULL, 0, ck_pmset_fail,
     su_pmset_fail},
    {"lpm-fallback", "invalid config at start, Low Power Mode left on by mode=lpm", 600, false, l_idle, NULL, 0,
     ck_fallback, su_fallback},
    {"lpm-fallback-auto", "invalid config at start, then fixed to auto via SIGHUP", 900, false, l_idle,
     ev_fallback_fixed, 1, ck_fallback_fixed, su_fallback},
    {"lpm-fallback-off", "invalid config at start, then fixed to off via SIGHUP", 900, false, l_idle,
     ev_fallback_fixed_off, 0, ck_fallback_fixed, su_fallback},
    {"lpm-kext-start", "start in mode=lpm while the kext is loaded", 600, false, l_idle, NULL, 1, ck_lpm_kext,
     su_lpm_kext},
    {"lpm-partial-off", "lpm->off while 'pmset -b' fails for 100 s", 900, false, l_idle, ev_partial_leave, 1,
     ck_partial_leave, su_lpm_both_off},
    {"lpm-partial-on", "lpm only half on (battery write fails), then auto", 900, false, l_idle, ev_partial_enter, 2,
     ck_partial_enter, su_partial_enter},
    {"lpm-kext-fail", "lpm->off while the kext cannot load for 600 s", 1200, false, l_idle, ev_leave_kext_fail, 1,
     ck_leave_kext_fail, su_lpm},
    {"lpm-unsupported", "mode=lpm on a macOS without Low Power Mode, kext available", 600, false, l_idle, NULL, 1,
     ck_unsupported, su_unsupported},
};

static int run_scenario(scenario_t *sc, bool verbose) {
    reset_world();
    if (!strcmp(sc->name, "bootfail")) sim_load_fail_until = 400;
    int saved = -1;
    if (!verbose) {
        fflush(stderr);
        saved = dup(STDERR_FILENO);
        int dn = open("/dev/null", O_WRONLY);
        dup2(dn, STDERR_FILENO);
        close(dn);
    }
    if (sc->setup) sc->setup();
    daemon_start(2, 5); /* as main does, with fewer boot retries */

    bool prev = S.turbo_on;
    bool msr_ok = true;
    double start = sim_now;
    for (double t = start; t < sc->duration; t += 1) {
        sim_now = t;
        if (sc->event) sc->event(t);
        physics_step(sc->load_at(t), sc->fans_stuck);
        if ((long)t % 2 == 0) tick();
        if (S.turbo_on != prev && nsw < MAXSW) {
            sw[nsw].t = t;
            sw[nsw].on = S.turbo_on;
            sw[nsw].why = g_last_reason;
            nsw++;
            prev = S.turbo_on;
        }
        /* msr-reset: within 4 s of the reset the MSR must be set again */
        if (!strcmp(sc->name, "msr-reset") && t == 2999 && S.turbo_on) msr_ok = false; /* must be OFF then */
        if (!strcmp(sc->name, "msr-reset") && t == 3004 && !sim_msr_off) msr_ok = false;
    }
    if (!verbose) {
        fflush(stderr);
        dup2(saved, STDERR_FILENO);
        close(saved);
    }
    char why[256];
    bool pass = sc->check(why, sizeof why);
    if (!strcmp(sc->name, "msr-reset")) pass = msr_ok;
    if (nsw > sc->max_switches) {
        pass = false;
        snprintf(why + strlen(why), sizeof why - strlen(why), "; %d switches > max %d", nsw, sc->max_switches);
    }
    printf("%-4s %-12s %-58s %s\n", pass ? "PASS" : "FAIL", sc->name, sc->what, why);
    if (verbose || !pass) {
        printf("      switches:");
        for (int i = 0; i < nsw; i++)
            printf(" %s@%.0f(%s)", sw[i].on ? "ON" : "OFF", sw[i].t, sw[i].why ? sw[i].why : "?");
        printf("\n");
    }
    return pass ? 0 : 1;
}

/* lpm_parse on real `pmset -g custom` layouts. */
static int parse_tests(void) {
    struct { const char *in; int rc, ac, battery, ups; } T[] = {
        {"Battery Power:\n lidwake 1\n lowpowermode         1\nAC Power:\n lowpowermode         0\n", 1, 0, 1, -1},
        {"AC Power:\n sleep 0\n lowpowermode 1\n", 1, 1, -1, -1},
        {"Battery Power:\n lowpowermode 0\nAC Power:\n lowpowermode 0\nUPS Power:\n lowpowermode 1\n", 1, 0, 0, 1},
        {"Battery Power:\n sleep 1\nAC Power:\n sleep 0\n", 0, 0, 0, 0},      /* no such setting */
        {"AC Power:\n lowpowermodex 1\n lowpowermode 7\n", 0, 0, 0, 0},        /* similar key, bad value */
        {" lowpowermode 1\n", 0, 0, 0, 0},                                         /* outside a section */
    };
    int fails = 0;
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
        char buf[256];
        strlcpy(buf, T[i].in, sizeof buf);
        lpm_t v = {9, 9, 9};
        int rc = lpm_parse(buf, &v);
        bool ok = rc == T[i].rc && (rc == 0 || (v.ac == T[i].ac && v.battery == T[i].battery && v.ups == T[i].ups));
        if (!ok) {
            printf("FAIL lpm_parse case %zu: rc %d ac %d battery %d ups %d\n", i, rc, v.ac, v.battery, v.ups);
            fails++;
        }
    }
    printf("%s lpm_parse      %zu pmset -g custom layouts\n", fails ? "FAIL" : "PASS", sizeof T / sizeof T[0]);
    return fails;
}

/* The status file the menu bar app reads. */
static bool st_get(const char *key, char *out, size_t outlen) {
    FILE *f = fopen(g_status_path, "r");
    if (!f) return false;
    char line[256];
    size_t kl = strlen(key);
    bool found = false;
    while (fgets(line, sizeof line, f))
        if (!strncmp(line, key, kl) && line[kl] == '=') {
            line[strcspn(line, "\n")] = 0;
            strlcpy(out, line + kl + 1, outlen);
            found = true;
        }
    fclose(f);
    return found;
}
static bool st_is(const char *key, const char *want) {
    char v[128];
    return st_get(key, v, sizeof v) && !strcmp(v, want);
}
static long long st_num(const char *key) {
    char v[128];
    return st_get(key, v, sizeof v) ? atoll(v) : -999;
}
static int status_tests(void) {
    int fails = 0;
#define STCHECK(cond, what)                              \
    do {                                                 \
        if (!(cond)) {                                   \
            printf("FAIL status file: %s\n", what);      \
            fails++;                                     \
        }                                                \
    } while (0)
    int saved = dup(STDERR_FILENO), dn = open("/dev/null", O_WRONLY);
    fflush(stderr);
    dup2(dn, STDERR_FILENO);
    close(dn);

    reset_world();
    unlink(g_status_path);
    daemon_start(2, 5);
    for (double t = 0; t <= 20; t += 1) {
        sim_now = t;
        physics_step(IDLE, false);
        if ((long)t % 2 == 0) tick();
    }
    long long now = (long long)time(NULL);
    STCHECK(st_is("version", "1") && st_is("mode", "auto") && st_is("turbo", "off") && st_is("hw", "0") &&
                st_is("kext", "1"),
            "start: auto, Turbo OFF, kext loaded");
    STCHECK(st_is("why", "daemon started") && llabs(st_num("since") - (now - 20)) <= 2, "start: why/since");
    STCHECK(st_is("paused_until", "0") && st_is("retrying", "0") && st_is("config_error", "0"), "start: not paused");
    STCHECK(llabs(st_num("on_not_before") - (now - 20 + 300)) <= 2, "start: Turbo may turn ON after min_off");
    STCHECK(st_num("temp") > 0 && st_num("temp_avg") > 0 && st_num("fan") >= 0 && st_num("power") >= 0 &&
                st_is("off_temp", "92") && st_is("on_temp", "72"),
            "start: readings and thresholds");
    STCHECK(st_is("lpm", "0") && st_num("lpm_cap_mhz") == -999, "start: Low Power Mode off, no cap");
    STCHECK(st_num("pid") == getpid() && llabs(st_num("updated") - now) <= 2 && st_is("interval", "2"), "start: pid/updated");

    /* Turbo turned ON by another app: auto pauses for manual_hold. */
    sim_kext = false;
    sim_msr_off = false;
    sim_now = 22;
    tick();
    now = (long long)time(NULL);
    STCHECK(st_is("turbo", "on") && st_is("hw", "1") && st_is("kext", "0"), "external ON: state");
    STCHECK(st_is("why", "changed outside this daemon") && llabs(st_num("paused_until") - (now + 1800)) <= 2,
            "external ON: paused for manual_hold");
    STCHECK(st_num("on_not_before") == -999, "external ON: no on_not_before while ON");

    /* mode=off: a manual change holds until reboot. */
    g_cfg.mode = MODE_OFF;
    sim_kext = true;
    sim_msr_off = true;
    sim_now = 24;
    tick();
    STCHECK(st_is("mode", "off") && st_is("turbo", "off") && st_is("paused_until", "-1"), "mode=off: until reboot");
    STCHECK(st_num("temp") == -999 && st_num("off_temp") == -999, "mode=off: no readings or thresholds");

    /* mode=lpm: Low Power Mode and its cap. */
    reset_world();
    g_cfg.mode = MODE_LPM;
    daemon_start(2, 5);
    sim_now = 2;
    tick();
    STCHECK(st_is("mode", "lpm") && st_is("lpm", "1") && st_is("lpm_cap_mhz", "2600"), "mode=lpm: Low Power Mode ON");
    STCHECK(st_is("lpm_error", "0") && st_is("why", "mode=lpm: Low Power Mode caps the CPU"),
            "mode=lpm: reason");

    /* mode=lpm on a macOS without the setting: flagged as an error. */
    reset_world();
    sim_lpm_unsupported = true;
    g_cfg.mode = MODE_LPM;
    daemon_start(2, 5);
    sim_now = 2;
    tick();
    STCHECK(st_is("lpm_error", "1") && st_is("lpm", "0"), "mode=lpm unsupported: lpm_error=1");

    /* CPUID found unreliable: hw=-1 so the app uses the daemon's own state. */
    reset_world();
    daemon_start(2, 5);
    S.cpuid_unreliable = true;
    sim_msr_off = false; /* CPUID says available although the kext is loaded */
    sim_now = 2;
    tick();
    STCHECK(st_is("hw", "-1") && st_is("turbo", "off"), "CPUID unreliable: hw=-1");

    /* Not written in dry-run. */
    unlink(g_status_path);
    g_dry_run = true;
    tick();
    g_dry_run = false;
    STCHECK(access(g_status_path, F_OK) != 0, "dry-run: no status file");
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s.tmp", g_status_path);
    STCHECK(access(tmp, F_OK) != 0, "no leftover .tmp");

    fflush(stderr);
    dup2(saved, STDERR_FILENO);
    close(saved);
    printf("%s status file   menu bar state\n", fails ? "FAIL" : "PASS");
#undef STCHECK
    return fails;
}

int main(int argc, char **argv) {
    static char state[] = "/tmp/mtt-sim-lpm.XXXXXX";
    int fd = mkstemp(state);
    if (fd < 0) return 2;
    close(fd);
    g_lpm_state_path = state;
    static char status[] = "/tmp/mtt-sim-status.XXXXXX";
    fd = mkstemp(status);
    if (fd < 0) return 2;
    close(fd);
    g_status_path = status;
    bool verbose = false;
    const char *only = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v")) verbose = true;
        else only = argv[i];
    }
    int fails = 0, n = 0;
    for (size_t i = 0; i < sizeof SCEN / sizeof SCEN[0]; i++) {
        if (only && strcmp(only, SCEN[i].name)) continue;
        fails += run_scenario(&SCEN[i], verbose);
        n++;
    }
    printf("%d/%d scenarios passed\n", n - fails, n);
    if (!only) fails += parse_tests();
    if (!only) fails += status_tests();
    unlink(state);
    unlink(status);
    return fails ? 1 : 0;
}
