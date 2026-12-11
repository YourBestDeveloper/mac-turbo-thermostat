/*
 * mac-turbo-thermostatd
 *
 * Controls Intel Turbo Boost on macOS through the "DisableTurboBoost" kernel
 * extension (github.com/nanoant/DisableTurboBoost.kext, MIT):
 *
 *   - kext loaded   -> IA32_MISC_ENABLE bit 38 set on every CPU -> Turbo OFF
 *   - kext unloaded -> bit cleared                              -> Turbo ON
 *
 * Run as a LaunchDaemon (root):
 *
 *   1. At start (boot) it turns Turbo OFF, retrying until kernelmanagerd
 *      accepts requests, and keeps retrying every 30 s if that fails.
 *
 *   2. mode = auto: every `interval` s it reads the SMC and switches Turbo with
 *      wide hysteresis, sustain timers, minimum dwell times and back-off:
 *
 *      Turbo ON -> OFF, any of
 *        A  temp_avg >= off_temp                                 for off_sustain s
 *        B  fan_avg >= off_fan_pct and temp_avg >= off_fan_min_temp  for off_sustain s
 *           (A/B take effect once Turbo has been ON for min_on s)
 *        C  raw temp >= critical_temp for critical_sustain s (ignores min_on/manual)
 *
 *      Turbo OFF -> ON, after Turbo has been OFF for min_off s (doubled on each
 *      quick re-trip, up to max_min_off), either
 *        1  temp_avg <= on_temp and fan_avg <= on_fan_pct and power_avg <= on_power
 *           for on_sustain s
 *        2  temp_avg <= idle_on_temp and power_avg <= idle_on_power
 *           for idle_on_sustain s (fans ignored: an external display keeps the
 *           fans high through the dGPU even when the CPU is idle)
 *
 *      temp = first readable key of temp_keys (TCXC = CPU package via PECI),
 *      fan  = fastest fan as % of its min..max range, power = CPU rail (PC0R).
 *      Averages are exponential moving averages over ema_seconds.
 *
 *      mode = off: Turbo stays OFF.
 *
 *      mode = lpm: no kext. macOS Low Power Mode is turned on once for every
 *      power source (XCPM then caps the CPU ratio, 2.6 GHz on an i9-9980HK);
 *      the user's own setting is saved first and put back when the mode
 *      changes or on uninstall (--restore-lpm). Never switched by temperature:
 *      Low Power Mode has system-wide side effects. If the user turns it off,
 *      that stays until the daemon restarts.
 *
 *   3. After every wake it makes sure Turbo is still OFF if it should be.
 *
 *   4. If someone else toggles the kext (another app, kextunload),
 *      that choice is respected for manual_hold s (mode=off: until reboot). The
 *      daemon's own failed attempts are retried, never mistaken for that.
 *
 * The real hardware state is read without root from CPUID.06H:EAX[1], which
 * is cleared while IA32_MISC_ENABLE[38] is set. If the kext is loaded but the
 * CPU reports Turbo available again (MSR reset by firmware), it is reloaded.
 *
 * Settings: /usr/local/etc/mac-turbo-thermostat.conf (key = value), reread on SIGHUP.
 */

#include "smc.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/kext/KextManager.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <cpuid.h>
#include <ctype.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define DEFAULT_KEXT "/Library/Extensions/DisableTurboBoost.kext"
#define DEFAULT_CONFIG "/usr/local/etc/mac-turbo-thermostat.conf"
/* The user's Low Power Mode setting from before mode=lpm changed it. */
#define DEFAULT_LPM_STATE "/var/db/mac-turbo-thermostat.lpm"
/* State for the menu bar app (world-readable key=value, rewritten every tick). */
#define DEFAULT_STATUS "/var/run/mac-turbo-thermostat.status"

#define BOOT_RETRY_INTERVAL_SEC 5
#define BOOT_RETRY_MAX_ATTEMPTS 36   /* ~3 minutes */
#define WAKE_RETRY_INTERVAL_SEC 3
#define WAKE_RETRY_MAX_ATTEMPTS 10
#define SENSOR_FAIL_LIMIT 3          /* consecutive failed temp reads -> Turbo OFF */
#define SWITCH_RETRY_BACKOFF_SEC 30  /* after a failed kext load/unload */
#define SUMMARY_EVERY_SEC 600        /* periodic status line in the log */
#define EMA_RESEED_GAP_SEC 10        /* longer gap between samples (sleep, stall): restart averages */
#define BACKOFF_DECAY_SEC 1800       /* one back-off level is forgiven per 30 min without re-trip */

/* ---------------------------------------------------------------- config */

enum { MODE_AUTO, MODE_OFF, MODE_LPM };
static const char *mode_name(int m) { return m == MODE_AUTO ? "auto" : m == MODE_OFF ? "off" : "lpm"; }

typedef struct {
    int mode;
    char kext_path[1024];
    double interval;
    char temp_keys[128]; /* comma list; the first readable key is used */
    char power_key[8];
    double ema_seconds;
    /* Turbo OFF */
    double off_temp, off_fan_pct, off_fan_min_temp, off_sustain;
    double critical_temp, critical_sustain;
    /* Turbo ON */
    double on_temp, on_fan_pct, on_power, on_sustain;
    double idle_on_temp, idle_on_power, idle_on_sustain;
    /* dwell / anti-flap */
    double min_on, min_off, max_min_off, retrip_window;
    double manual_hold;
} cfg_t;

static void cfg_defaults(cfg_t *c) {
    memset(c, 0, sizeof *c);
    c->mode = MODE_AUTO;
    strlcpy(c->kext_path, DEFAULT_KEXT, sizeof c->kext_path);
    c->interval = 2;
    strlcpy(c->temp_keys, "TCXC,TCMX", sizeof c->temp_keys);
    strlcpy(c->power_key, "PC0R", sizeof c->power_key);
    c->ema_seconds = 15;
    c->off_temp = 92;
    c->off_fan_pct = 90;
    c->off_fan_min_temp = 85;
    c->off_sustain = 20;
    c->critical_temp = 99;
    c->critical_sustain = 30;
    c->on_temp = 72;
    c->on_fan_pct = 60;
    c->on_power = 20;
    c->on_sustain = 120;
    c->idle_on_temp = 68;
    c->idle_on_power = 10;
    c->idle_on_sustain = 300;
    c->min_on = 60;
    c->min_off = 300;
    c->max_min_off = 1800;
    c->retrip_window = 600;
    c->manual_hold = 1800;
}

static char *trim(char *s) {
    while (isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = 0;
    return s;
}

/* Returns false (leaving *c untouched) on a malformed file. A missing file is
 * fine: defaults are used. */
static bool cfg_load(const char *path, cfg_t *c, char *err, size_t errlen) {
    cfg_t n = *c;
    FILE *f = fopen(path, "r");
    if (!f) {
        if (errno == ENOENT) return true;
        snprintf(err, errlen, "%s: %s", path, strerror(errno));
        return false;
    }
    struct { const char *name; double *dst; double lo, hi; } nums[] = {
        {"interval", &n.interval, 0.5, 60},
        {"ema_seconds", &n.ema_seconds, 0, 600},
        {"off_temp", &n.off_temp, 50, 105},
        {"off_fan_pct", &n.off_fan_pct, 0, 101},
        {"off_fan_min_temp", &n.off_fan_min_temp, 0, 105},
        {"off_sustain", &n.off_sustain, 0, 3600},
        {"critical_temp", &n.critical_temp, 60, 110},
        {"critical_sustain", &n.critical_sustain, 0, 600},
        {"on_temp", &n.on_temp, 30, 100},
        {"on_fan_pct", &n.on_fan_pct, 0, 101},
        {"on_power", &n.on_power, 0, 200},
        {"on_sustain", &n.on_sustain, 0, 3600},
        {"idle_on_temp", &n.idle_on_temp, 0, 100},
        {"idle_on_power", &n.idle_on_power, 0, 200},
        {"idle_on_sustain", &n.idle_on_sustain, 0, 7200},
        {"min_on", &n.min_on, 0, 86400},
        {"min_off", &n.min_off, 0, 86400},
        {"max_min_off", &n.max_min_off, 0, 86400},
        {"retrip_window", &n.retrip_window, 0, 86400},
        {"manual_hold", &n.manual_hold, 0, 86400},
    };
    char *line = NULL;
    size_t cap = 0;
    int lineno = 0;
    bool ok = true;
    while (ok && getline(&line, &cap, f) >= 0) { /* whole physical lines, any length */
        lineno++;
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        char *s = trim(line);
        if (!*s) continue;
        char *eq = strchr(s, '=');
        if (!eq) {
            snprintf(err, errlen, "%s:%d: expected key = value", path, lineno);
            ok = false;
            break;
        }
        *eq = 0;
        char *k = trim(s), *v = trim(eq + 1);
        char *end;
        double d = strtod(v, &end);
        bool num = *v && *end == 0;
        bool known = false;
        for (size_t i = 0; i < sizeof nums / sizeof nums[0]; i++) {
            if (strcmp(k, nums[i].name)) continue;
            known = true;
            if (!num || !(d >= nums[i].lo && d <= nums[i].hi)) { /* rejects nan too */
                snprintf(err, errlen, "%s:%d: %s must be a number in [%g, %g]", path, lineno, k, nums[i].lo,
                         nums[i].hi);
                ok = false;
            } else {
                *nums[i].dst = d;
            }
        }
        if (known) continue;
        if (!strcmp(k, "mode")) {
            if (!strcmp(v, "auto")) n.mode = MODE_AUTO;
            else if (!strcmp(v, "off")) n.mode = MODE_OFF;
            else if (!strcmp(v, "lpm")) n.mode = MODE_LPM;
            else {
                snprintf(err, errlen, "%s:%d: mode must be auto, off or lpm", path, lineno);
                ok = false;
            }
        } else if (!strcmp(k, "temp_keys")) {
            strlcpy(n.temp_keys, v, sizeof n.temp_keys);
        } else if (!strcmp(k, "power_key")) {
            if (strlen(v) != 4 && strcmp(v, "none")) {
                snprintf(err, errlen, "%s:%d: power_key must be a 4-character SMC key or none", path, lineno);
                ok = false;
            } else {
                strlcpy(n.power_key, v, sizeof n.power_key);
            }
        } else if (!strcmp(k, "kext")) {
            if (v[0] != '/') {
                snprintf(err, errlen, "%s:%d: kext must be an absolute path", path, lineno);
                ok = false;
            } else {
                strlcpy(n.kext_path, v, sizeof n.kext_path);
            }
        } else {
            snprintf(err, errlen, "%s:%d: unknown key '%s'", path, lineno, k);
            ok = false;
        }
    }
    free(line);
    fclose(f);
    if (!ok) return false;

    /* Sanity checks that keep the hysteresis meaningful. */
    const char *bad = NULL;
    if (n.on_temp >= n.off_temp) bad = "on_temp must be lower than off_temp";
    else if (n.idle_on_temp > n.on_temp) bad = "idle_on_temp must not be higher than on_temp";
    else if (n.on_fan_pct >= n.off_fan_pct) bad = "on_fan_pct must be lower than off_fan_pct";
    else if (n.critical_temp <= n.off_temp) bad = "critical_temp must be higher than off_temp";
    else if (n.max_min_off < n.min_off) bad = "max_min_off must not be lower than min_off";
    if (bad) {
        snprintf(err, errlen, "%s: %s", path, bad);
        return false;
    }
    *c = n;
    return true;
}

/* --------------------------------------------------------------- globals */

static cfg_t g_cfg;
static const char *g_config_path = DEFAULT_CONFIG;
static const char *g_kext_override = NULL;
/* CFBundleIdentifier of the kext in use, read from its Info.plist, so any
 * build of DisableTurboBoost.kext works whatever its bundle id. */
static char g_bundle_id[256] = ""; /* empty until known */
static bool g_dry_run = false;
static bool g_check_only = false; /* --check-config: settings only, no kext lookup */
static bool g_cfg_fallback = false; /* the config was invalid at start: running on mode=off defaults */
static const char *g_lpm_state_path = DEFAULT_LPM_STATE;
static const char *g_status_path = DEFAULT_STATUS; /* NULL: not written */

/* Low Power Mode setting per power source (pmset -c / -b / -u):
 * 0 or 1, or -1 if this Mac has no such source. */
typedef struct {
    int ac, battery, ups;
} lpm_t;
/* Platform access (tests/sim.c provides fakes). */
static int lpm_read(lpm_t *v);        /* 1 = read, 0 = no lowpowermode setting, -1 = pmset failed */
static bool lpm_write(const lpm_t *v); /* sets the sources that are >= 0 */
static int lpm_active(void);          /* XCPM's view: 1/0, -1 = unknown */
static int lpm_cap_mhz(void);         /* CPU cap in Low Power Mode, 0 = unknown */
static void status_write(double now); /* state for the menu bar app */
static bool g_in_retry = false;       /* inside a blocking retry loop (status file: retrying=1) */

/* Parse `pmset -g custom` output (modified in place): "<Source> Power:"
 * headers, then " lowpowermode N". 1 = found, 0 = no such setting. */
static int lpm_parse(char *buf, lpm_t *v) {
    lpm_t r = {-1, -1, -1};
    int *cur = NULL;
    bool any = false;
    for (char *save, *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (!isspace((unsigned char)line[0])) { /* section header */
            cur = !strncmp(line, "AC Power:", 9)        ? &r.ac
                  : !strncmp(line, "Battery Power:", 14) ? &r.battery
                  : !strncmp(line, "UPS Power:", 10)     ? &r.ups
                                                         : NULL;
            continue;
        }
        char key[32];
        int val;
        if (cur && sscanf(line, " %31s %d", key, &val) == 2 && !strcmp(key, "lowpowermode") &&
            (val == 0 || val == 1)) {
            *cur = val;
            any = true;
        }
    }
    if (any) *v = r;
    return any ? 1 : 0;
}

static io_connect_t g_root_port = MACH_PORT_NULL;
static IONotificationPortRef g_notify_port = NULL;
static io_object_t g_notifier = MACH_PORT_NULL;
static dispatch_queue_t g_work_q;
static dispatch_source_t g_timer;

/* Sensor readings and averages. */
typedef struct {
    bool valid;          /* averages seeded */
    double last_t;       /* monotonic time of last sample */
    double temp, fan, power;            /* latest raw values */
    double temp_avg, fan_avg, power_avg;
    bool fan_ok, power_ok;              /* fan/power readable this sample */
    const char *temp_key;               /* key actually used */
} readings_t;

/* Controller state: only touched on g_work_q. */
static struct {
    bool turbo_on;          /* last commanded / adopted state */
    double last_switch;     /* monotonic seconds of the last ON/OFF change */
    double last_on;         /* when Turbo last went ON */
    double hot_since, cool_since, idle_since, critical_since; /* <0 = not active */
    double manual_until;    /* auto control paused until then; INFINITY = until reboot */
    double retry_after;     /* back-off after a failed switch */
    double last_summary;
    int backoff;            /* min_off doubles per level */
    double last_retrip;
    int sensor_fail;
    bool kext_seen;         /* kext state last observed after our own action */
    bool own_failure;       /* our last attempt to turn Turbo OFF failed: retry */
    bool cpuid_unreliable;  /* reload did not change CPUID: stop trusting it */
    bool warned_power;
    bool lpm_pending;       /* turning Low Power Mode on (mode=lpm) or back failed: retry */
    bool lpm_unsupported;   /* this macOS has no lowpowermode setting */
    double lpm_retry_after;
    int lpm_seen;           /* Low Power Mode as last observed in mode=lpm; -1 = unknown */
    const char *why;        /* why Turbo is in its current state (status file) */
    double why_at;          /* since when */
    readings_t r;
} S;

static smc_t g_smc;
static bool g_smc_open = false;
static const char *g_last_reason = ""; /* reason of the last switch (tests) */

/* ------------------------------------------------------------------- log */

static void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logmsg(const char *fmt, ...) {
    char ts[32];
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
    char buf[1024];
    int n = snprintf(buf, sizeof buf, "%s [%d] ", ts, getpid());
    va_list ap;
    va_start(ap, fmt);
    if (n > 0 && n < (int)sizeof buf) n += vsnprintf(buf + n, sizeof buf - n, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof buf - 2) n = sizeof buf - 2;
    buf[n++] = '\n';
    (void)!write(STDERR_FILENO, buf, (size_t)n); /* one write: lines never interleave */
}

#ifndef SIM /* platform access; tests/sim.c provides fakes */
static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts); /* keeps counting during sleep */
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* Turbo as the CPU reports it: 1 = available, 0 = disabled, -1 = unknown.
 * IA32_MISC_ENABLE[38] (what the kext sets) clears CPUID.06H:EAX[1]. The bit
 * is package-scoped, so the CPU this runs on does not matter. */
static int hw_turbo(void) {
    unsigned a, b, c, d;
    if (!__get_cpuid(6, &a, &b, &c, &d)) return -1;
    return (int)((a >> 1) & 1);
}

/* ------------------------------------------------------------ kext state */

/* Find a loaded DisableTurboBoost kext of any vendor prefix (bundle id ending
 * in ".DisableTurboBoost"). macOS reports the staged copy under
 * /Library/StagedExtensions; the original path is returned. No root needed. */
static bool loaded_dtb_kext(char *id, size_t idlen, char *path, size_t pathlen) {
    const void *keys[] = {CFSTR("OSBundlePath")};
    CFArrayRef want = CFArrayCreate(NULL, keys, 1, &kCFTypeArrayCallBacks);
    CFDictionaryRef all = want ? KextManagerCopyLoadedKextInfo(NULL, want) : NULL;
    if (want) CFRelease(want);
    if (!all) return false;
    bool found = false;
    CFIndex n = CFDictionaryGetCount(all);
    const void **ids = calloc((size_t)n + 1, sizeof *ids), **vals = calloc((size_t)n + 1, sizeof *vals);
    if (ids && vals) {
        CFDictionaryGetKeysAndValues(all, ids, vals);
        const char *sfx = ".DisableTurboBoost", *staged = "/Library/StagedExtensions";
        size_t sl = strlen(sfx), stl = strlen(staged);
        for (CFIndex i = 0; i < n && !found; i++) {
            char bid[256], p[PATH_MAX];
            if (CFGetTypeID(ids[i]) != CFStringGetTypeID() ||
                !CFStringGetCString(ids[i], bid, sizeof bid, kCFStringEncodingUTF8)) continue;
            size_t len = strlen(bid);
            if (len <= sl || strcmp(bid + len - sl, sfx)) continue;
            if (CFGetTypeID(vals[i]) != CFDictionaryGetTypeID()) continue;
            CFStringRef ps = CFDictionaryGetValue(vals[i], CFSTR("OSBundlePath"));
            if (!ps || CFGetTypeID(ps) != CFStringGetTypeID() ||
                !CFStringGetCString(ps, p, sizeof p, kCFStringEncodingUTF8)) continue;
            const char *src = (!strncmp(p, staged, stl) && p[stl] == '/') ? p + stl : p;
            struct stat st;
            strlcpy(id, bid, idlen);
            /* still loaded even if its source folder is gone: report it, without a path */
            strlcpy(path, (stat(src, &st) == 0 && S_ISDIR(st.st_mode)) ? src : "", pathlen);
            found = true;
        }
    }
    free(ids);
    free(vals);
    CFRelease(all);
    return found;
}

static bool kext_is_loaded(void) {
    if (!g_bundle_id[0]) return false;
    CFStringRef bid = CFStringCreateWithCString(NULL, g_bundle_id, kCFStringEncodingUTF8);
    if (!bid) return false;
    CFArrayRef ids = CFArrayCreate(NULL, (const void **)&bid, 1, &kCFTypeArrayCallBacks);
    CFDictionaryRef info = ids ? KextManagerCopyLoadedKextInfo(ids, NULL) : NULL;
    if (ids) CFRelease(ids);
    bool loaded = info && CFDictionaryContainsKey(info, bid);
    if (info) CFRelease(info);
    CFRelease(bid);
    return loaded;
}

static int run(const char *const argv[]) {
    char cmd[1200] = "";
    for (int i = 0; argv[i]; i++) {
        if (i) strlcat(cmd, " ", sizeof cmd);
        strlcat(cmd, argv[i], sizeof cmd);
    }
    if (g_dry_run) {
        logmsg("dry-run: would run: %s", cmd);
        return 0;
    }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, STDERR_FILENO, STDOUT_FILENO);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    /* Children get default signal dispositions, not our SIG_IGNs. */
    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
    sigset_t all;
    sigfillset(&all);
    posix_spawnattr_setsigdefault(&at, &all);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGDEF);
    pid_t pid;
    int rc = posix_spawn(&pid, argv[0], &fa, &at, (char *const *)argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    if (rc != 0) {
        logmsg("spawn failed: %s: %s", cmd, strerror(rc));
        return -1;
    }
    int status;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            logmsg("waitpid failed: %s", strerror(errno));
            return -1;
        }
    }
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (code != 0) logmsg("command failed (exit %d): %s", code, cmd);
    return code;
}

static bool path_exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0;
}

/* Run argv and capture its stdout (NUL-terminated, truncated to outlen).
 * Returns the exit code, or -1. Not affected by --dry-run: read-only uses. */
static int run_capture(const char *const argv[], char *out, size_t outlen) {
    int fds[2];
    if (pipe(fds) != 0) return -1;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, fds[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&fa, fds[0]);
    posix_spawn_file_actions_addclose(&fa, fds[1]);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
    sigset_t all;
    sigfillset(&all);
    posix_spawnattr_setsigdefault(&at, &all);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGDEF);
    pid_t pid;
    int rc = posix_spawn(&pid, argv[0], &fa, &at, (char *const *)argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    close(fds[1]);
    if (rc != 0) {
        close(fds[0]);
        logmsg("spawn failed: %s: %s", argv[0], strerror(rc));
        return -1;
    }
    size_t len = 0;
    for (;;) { /* read to EOF even past outlen, so the child never blocks */
        char tmp[4096];
        ssize_t n = read(fds[0], tmp, sizeof tmp);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        size_t take = len + 1 < outlen ? outlen - 1 - len : 0;
        if (take > (size_t)n) take = (size_t)n;
        memcpy(out + len, tmp, take);
        len += take;
    }
    if (outlen) out[len] = 0;
    close(fds[0]);
    int status;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static int lpm_read(lpm_t *v) {
    static char buf[16384];
    const char *argv[] = {"/usr/bin/pmset", "-g", "custom", NULL};
    if (run_capture(argv, buf, sizeof buf) != 0) return -1;
    return lpm_parse(buf, v);
}

static bool lpm_write(const lpm_t *v) {
    struct { int val; const char *flag; } src[] = {{v->ac, "-c"}, {v->battery, "-b"}, {v->ups, "-u"}};
    bool ok = true;
    for (size_t i = 0; i < sizeof src / sizeof src[0]; i++) {
        if (src[i].val < 0) continue;
        const char *argv[] = {"/usr/bin/pmset", src[i].flag, "lowpowermode", src[i].val ? "1" : "0", NULL};
        if (run(argv) != 0) ok = false;
    }
    return ok;
}

static int lpm_active(void) {
    int v = 0;
    size_t len = sizeof v;
    if (sysctlbyname("machdep.xcpm.lpm_enabled", &v, &len, NULL, 0) != 0) return -1;
    return v ? 1 : 0;
}

/* XCPM's CPU ratio cap in Low Power Mode, in MHz (0 = unknown). */
static int lpm_cap_mhz(void) {
    int v = 0;
    size_t len = sizeof v;
    if (sysctlbyname("machdep.xcpm.lpm_plimit_max_100mhz_ratio", &v, &len, NULL, 0) != 0 || v <= 0) return 0;
    return v * 100;
}

#endif /* SIM */

/* kextutil first: it is the established way to load this
 * (approved) kext. kmutil is the fallback. */
static bool kext_load(void) {
    const char *path = g_cfg.kext_path;
    if (!path_exists(path)) {
        logmsg("ERROR: kext not found at %s", path);
        return false;
    }
    const char *kextutil[] = {"/usr/bin/kextutil", path, NULL};
    run(kextutil);
    if (g_dry_run || kext_is_loaded()) return true;
    const char *kmutil[] = {"/usr/bin/kmutil", "load", "-p", path, NULL};
    run(kmutil);
    return kext_is_loaded();
}

static bool kext_unload(void) {
    const char *kextunload[] = {"/sbin/kextunload", "-b", g_bundle_id, NULL};
    run(kextunload);
    if (g_dry_run || !kext_is_loaded()) return true;
    const char *kmutil[] = {"/usr/bin/kmutil", "unload", "-b", g_bundle_id, NULL};
    run(kmutil);
    return !kext_is_loaded();
}

/* Turbo OFF. With force_reload, rewrite the MSR unless the CPU already
 * reports Turbo disabled. */
static bool turbo_disable(bool force_reload) {
    if (kext_is_loaded()) {
        if (!force_reload) return true;
        if (hw_turbo() == 0 && !S.cpuid_unreliable) return true;
        if (!kext_unload()) logmsg("WARNING: unload before reload failed; trying load anyway");
    }
    return kext_load();
}

static bool turbo_disable_with_retry(bool force_reload, int attempts, unsigned interval) {
    for (int i = 1; i <= attempts; i++) {
        if (turbo_disable(force_reload)) {
            g_in_retry = false;
            return true;
        }
        if (i < attempts) {
            logmsg("attempt %d/%d to turn Turbo OFF failed; retrying in %us", i, attempts, interval);
            g_in_retry = true; /* the timer cannot run meanwhile: report it here */
            status_write(now_sec());
            sleep(interval);
        }
    }
    g_in_retry = false;
    logmsg("ERROR: could not turn Turbo OFF after %d attempts; will keep retrying every %ds", attempts,
           SWITCH_RETRY_BACKOFF_SEC);
    return false;
}

/* ------------------------------------------------------- Low Power Mode */

static void set_turbo(bool on, const char *why, double now, bool counts_as_retrip);

static bool lpm_all_on(const lpm_t *v) {
    return (v->ac >= 0 || v->battery >= 0 || v->ups >= 0) && v->ac != 0 && v->battery != 0 && v->ups != 0;
}

static const char *lpm_fmt(const lpm_t *v) {
    static char buf[64];
    buf[0] = 0;
    struct { int val; const char *name; } src[] = {{v->ac, "AC"}, {v->battery, "battery"}, {v->ups, "UPS"}};
    for (size_t i = 0; i < sizeof src / sizeof src[0]; i++) {
        if (src[i].val < 0) continue;
        char part[24];
        snprintf(part, sizeof part, "%s%s %s", buf[0] ? ", " : "", src[i].name, src[i].val ? "on" : "off");
        strlcat(buf, part, sizeof buf);
    }
    return buf;
}

static bool lpm_valid(int v) { return v >= -1 && v <= 1; }

/* The saved setting, if mode=lpm has changed Low Power Mode. */
static bool lpm_state_load(lpm_t *v) {
    FILE *f = fopen(g_lpm_state_path, "r");
    if (!f) return false;
    lpm_t r;
    bool ok = fscanf(f, "ac=%d battery=%d ups=%d", &r.ac, &r.battery, &r.ups) == 3 && lpm_valid(r.ac) &&
              lpm_valid(r.battery) && lpm_valid(r.ups);
    fclose(f);
    if (!ok) logmsg("WARNING: ignoring malformed %s", g_lpm_state_path);
    else *v = r;
    return ok;
}

static bool lpm_state_save(const lpm_t *v) {
    if (g_dry_run) {
        logmsg("dry-run: would save the Low Power Mode setting (%s) to %s", lpm_fmt(v), g_lpm_state_path);
        return true;
    }
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s.tmp", g_lpm_state_path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
    if (fd < 0) return false;
    char line[64];
    int n = snprintf(line, sizeof line, "ac=%d battery=%d ups=%d\n", v->ac, v->battery, v->ups);
    bool ok = write(fd, line, (size_t)n) == n && fsync(fd) == 0;
    ok = close(fd) == 0 && ok;
    if (ok && rename(tmp, g_lpm_state_path) == 0) return true;
    unlink(tmp);
    return false;
}

static void lpm_state_remove(void) {
    if (g_dry_run) return;
    if (unlink(g_lpm_state_path) != 0 && errno != ENOENT)
        logmsg("WARNING: cannot remove %s: %s", g_lpm_state_path, strerror(errno));
}

/* mode=lpm: turn Low Power Mode on for every power source. The user's own
 * setting is saved first, and an existing saved one is kept: it is from
 * before the first change. Then the kext is unloaded, since Low Power Mode
 * caps the CPU instead. */
static bool lpm_enter(void) {
    lpm_t cur, saved;
    int r = lpm_read(&cur);
    if (r == 0) {
        logmsg("ERROR: this macOS has no Low Power Mode setting (pmset lowpowermode); mode=lpm does nothing");
        S.lpm_unsupported = true;
        return false;
    }
    if (r < 0) {
        logmsg("ERROR: cannot read the Low Power Mode setting (pmset -g custom)");
        return false;
    }
    if (!lpm_state_load(&saved)) {
        if (!lpm_state_save(&cur)) {
            logmsg("ERROR: cannot save the current Low Power Mode setting to %s (%s); not changing it",
                   g_lpm_state_path, strerror(errno));
            return false;
        }
        saved = cur;
    }
    if (!lpm_all_on(&cur)) {
        lpm_t on = cur;
        if (on.ac >= 0) on.ac = 1;
        if (on.battery >= 0) on.battery = 1;
        if (on.ups >= 0) on.ups = 1;
        bool ok = lpm_write(&on);
        if (!g_dry_run && ok) ok = lpm_read(&cur) > 0 && lpm_all_on(&cur);
        if (!ok) {
            logmsg("ERROR: could not turn Low Power Mode on");
            return false;
        }
    }
    int cap = lpm_cap_mhz();
    char capbuf[32] = "";
    if (cap) snprintf(capbuf, sizeof capbuf, " at %d MHz", cap);
    logmsg("Low Power Mode ON (mode=lpm): CPU capped%s; your setting (%s) is put back on a mode change or uninstall",
           capbuf, lpm_fmt(&saved));
    if (kext_is_loaded()) {
        if (kext_unload()) logmsg("kext unloaded: Low Power Mode limits the CPU instead");
        else logmsg("WARNING: could not unload the kext; Turbo stays fully OFF");
    }
    bool was_on = S.turbo_on;
    S.kext_seen = kext_is_loaded();
    S.turbo_on = !S.kext_seen;
    S.lpm_seen = -1; /* observed afresh by the next tick */
    if (S.turbo_on != was_on || !S.why || strncmp(S.why, "mode=lpm", 8)) {
        S.why = S.turbo_on ? "mode=lpm: Low Power Mode caps the CPU" : "mode=lpm: the kext could not be unloaded";
        S.why_at = now_sec();
    }
    return true;
}

/* Put back the setting lpm_enter saved, per power source: a source that is
 * still on (as mode=lpm left it) gets its saved value; one the user has turned
 * off stays off. Deciding per source also undoes a partial write of our own
 * (pmset failing for one source, or a stop in between). The saved file is
 * removed only once every write has succeeded. Nothing saved: nothing to do. */
static bool lpm_leave(void) {
    lpm_t saved, cur;
    if (!lpm_state_load(&saved)) return true;
    int r = lpm_read(&cur);
    if (r < 0) {
        logmsg("ERROR: cannot read the Low Power Mode setting (pmset -g custom)");
        return false;
    }
    if (r == 0) {
        logmsg("Low Power Mode setting no longer exists; dropping the saved one (%s)", lpm_fmt(&saved));
        lpm_state_remove();
        return true;
    }
    lpm_t w = {-1, -1, -1};
    int *sv[] = {&saved.ac, &saved.battery, &saved.ups}, *cv[] = {&cur.ac, &cur.battery, &cur.ups},
        *wv[] = {&w.ac, &w.battery, &w.ups};
    bool write = false, kept = false;
    for (int i = 0; i < 3; i++) {
        if (*sv[i] < 0 || *cv[i] < 0) continue;
        if (*cv[i] == 1 && *sv[i] == 0) {
            *wv[i] = 0;
            write = true;
        } else if (*cv[i] == 0 && *sv[i] == 1) {
            kept = true; /* turned off by the user since: theirs */
        }
    }
    if (write && !lpm_write(&w)) {
        logmsg("ERROR: could not restore the Low Power Mode setting (%s)", lpm_fmt(&saved));
        return false;
    }
    if (kept) logmsg("Low Power Mode was turned off after mode=lpm set it; keeping that (now %s)", lpm_fmt(&cur));
    if (write) logmsg("Low Power Mode setting restored (%s)", lpm_fmt(&saved));
    else if (!kept) logmsg("Low Power Mode already matches your setting (%s)", lpm_fmt(&saved));
    lpm_state_remove();
    return true;
}

/* Bring Low Power Mode in line with the mode: on for lpm, else back. */
static void lpm_apply(double now) {
    bool ok, deferred = false;
    S.lpm_unsupported = false;
    if (g_cfg.mode != MODE_LPM && S.own_failure && !g_dry_run) {
        /* Turbo is not OFF yet (kext load failing): Low Power Mode stays as
         * the CPU cap until it is. Retried from tick(). */
        lpm_t saved;
        if (!lpm_state_load(&saved)) {
            S.lpm_pending = false;
            return;
        }
        if (!S.lpm_pending) logmsg("keeping Low Power Mode on until Turbo is OFF");
        ok = false;
        deferred = true;
    } else {
        ok = g_cfg.mode == MODE_LPM ? lpm_enter() : lpm_leave();
    }
    S.lpm_pending = !ok && !S.lpm_unsupported;
    if (S.lpm_pending) {
        S.lpm_retry_after = now + SWITCH_RETRY_BACKOFF_SEC;
        if (!deferred) logmsg("will retry the Low Power Mode change in %ds", SWITCH_RETRY_BACKOFF_SEC);
    }
    /* mode=lpm but Low Power Mode is not on: if a kext is known, keep Turbo
     * OFF with it meanwhile rather than leave the CPU uncapped. */
    if (!ok && !deferred && g_cfg.mode == MODE_LPM && S.turbo_on && g_bundle_id[0])
        set_turbo(false, "Low Power Mode could not be turned on (fail-safe)", now, false);
}

/* mode=lpm: the user may turn Low Power Mode off (System Settings, pmset).
 * That choice stands until the daemon restarts; it is only logged. */
static void lpm_watch(void) {
    int a = lpm_active();
    if (a < 0) return;
    if (S.lpm_seen >= 0 && a != S.lpm_seen)
        logmsg("Low Power Mode turned %s outside this daemon; leaving it (mode=lpm turns it on again at the next start)",
               a ? "ON" : "OFF");
    S.lpm_seen = a;
}

/* --------------------------------------------------------------- sensors */

#ifndef SIM /* platform access; tests/sim.c provides fakes */
static bool smc_ensure(void) {
    if (!g_smc_open) g_smc_open = smc_open(&g_smc);
    return g_smc_open;
}

/* First readable key of cfg.temp_keys, with a plausibility range. */
static bool read_temp(double *out, const char **key_used) {
    static char used[5];
    char keys[sizeof g_cfg.temp_keys];
    strlcpy(keys, g_cfg.temp_keys, sizeof keys);
    for (char *save, *k = strtok_r(keys, ", ", &save); k; k = strtok_r(NULL, ", ", &save)) {
        double v;
        if (strlen(k) == 4 && smc_read_double(&g_smc, k, &v) && v >= 10 && v <= 125) {
            *out = v;
            strlcpy(used, k, sizeof used);
            *key_used = used;
            return true;
        }
    }
    return false;
}

/* Fastest fan as % of its min..max range (0 = idle, 100 = max). False if
 * unreadable or another app has taken manual control of a fan. */
static bool read_fan_pct(double *out) {
    double n;
    if (!smc_read_double(&g_smc, "FNum", &n) || n < 1) return false;
    bool any = false;
    double best = 0;
    for (int i = 0; i < (int)n && i < 10; i++) {
        char k[5];
        double ac, mn, mx, md;
        snprintf(k, sizeof k, "F%dMd", i);
        if (smc_read_double(&g_smc, k, &md) && md != 0) return false; /* manual fan control */
        snprintf(k, sizeof k, "F%dAc", i);
        if (!smc_read_double(&g_smc, k, &ac)) continue;
        snprintf(k, sizeof k, "F%dMn", i);
        if (!smc_read_double(&g_smc, k, &mn)) continue;
        snprintf(k, sizeof k, "F%dMx", i);
        if (!smc_read_double(&g_smc, k, &mx) || mx <= mn) continue;
        double pct = 100.0 * (ac - mn) / (mx - mn);
        pct = pct < 0 ? 0 : pct > 100 ? 100 : pct;
        any = true;
        if (pct > best) best = pct;
    }
    if (any) *out = best;
    return any;
}

static bool read_power(double *out) {
    if (!strcmp(g_cfg.power_key, "none")) return false;
    double v;
    if (!smc_read_double(&g_smc, g_cfg.power_key, &v) || !(v >= 0 && v <= 250)) return false;
    *out = v;
    return true;
}

#endif /* SIM */

static double ema(double avg, double x, double a) { return avg + a * (x - avg); }

/* A longer gap between samples (sleep, stall) restarts the averages. */
static double reseed_gap(void) { return fmax(EMA_RESEED_GAP_SEC, 3 * g_cfg.interval); }

/* Take one sample and update the averages. False if no temperature. */
static bool sensors_sample(readings_t *r) {
    double now = now_sec();
    double t, f = 0, p = 0;
    const char *key = NULL;
    if (!smc_ensure() || !read_temp(&t, &key)) return false;
    bool fan_ok = read_fan_pct(&f);
    bool power_ok = read_power(&p);

    double dt = now - r->last_t;
    bool reseed = !r->valid || dt > reseed_gap() || g_cfg.ema_seconds <= 0 || fan_ok != r->fan_ok ||
                  power_ok != r->power_ok;
    if (reseed) {
        r->temp_avg = t;
        r->fan_avg = f;
        r->power_avg = p;
    } else {
        double a = 1 - exp(-dt / g_cfg.ema_seconds);
        r->temp_avg = ema(r->temp_avg, t, a);
        r->fan_avg = ema(r->fan_avg, f, a);
        r->power_avg = ema(r->power_avg, p, a);
    }
    r->valid = true;
    r->last_t = now;
    r->temp = t;
    r->fan = f;
    r->power = p;
    r->fan_ok = fan_ok;
    r->power_ok = power_ok;
    r->temp_key = key;
    return true;
}

static const char *fmt_readings(const readings_t *r) {
    static char buf[160];
    char fan[32] = "n/a", pw[32] = "n/a";
    if (r->fan_ok) snprintf(fan, sizeof fan, "%.0f%% (avg %.0f%%)", r->fan, r->fan_avg);
    if (r->power_ok) snprintf(pw, sizeof pw, "%.1fW (avg %.1fW)", r->power, r->power_avg);
    snprintf(buf, sizeof buf, "%s %.1fC (avg %.1fC), fan %s, cpu %s", r->temp_key ? r->temp_key : "temp", r->temp,
             r->temp_avg, fan, pw);
    return buf;
}

/* ------------------------------------------------------------ controller */

static void reset_hold_timers(void) { S.hot_since = S.cool_since = S.idle_since = S.critical_since = -1; }

static double effective_min_off(void) {
    double v = g_cfg.min_off * pow(2, S.backoff);
    return v > g_cfg.max_min_off ? g_cfg.max_min_off : v;
}

static void set_turbo(bool on, const char *why, double now, bool counts_as_retrip) {
    bool ok = on ? kext_unload() : turbo_disable(false);
    S.kext_seen = kext_is_loaded();
    if (!ok) {
        logmsg("ERROR: failed to turn Turbo %s (%s); retrying in %ds", on ? "ON" : "OFF", why,
               SWITCH_RETRY_BACKOFF_SEC);
        S.retry_after = now + SWITCH_RETRY_BACKOFF_SEC;
        if (!on) S.own_failure = true;
        return;
    }
    S.own_failure = false;
    S.turbo_on = on;
    S.last_switch = now;
    reset_hold_timers();
    if (on) S.last_on = now;
    if (!on && counts_as_retrip && S.last_on >= 0 && now - S.last_on < g_cfg.retrip_window) {
        if (S.backoff < 16 && g_cfg.min_off * pow(2, S.backoff) < g_cfg.max_min_off) S.backoff++;
        S.last_retrip = now;
    }
    g_last_reason = why;
    S.why = why;
    S.why_at = now;
    logmsg("Turbo %s: %s | %s", on ? "ON " : "OFF", why, fmt_readings(&S.r));
    if (!on && S.backoff && g_cfg.mode == MODE_AUTO)
        logmsg("quick re-trip: Turbo stays OFF for at least %.0fs (back-off level %d)", effective_min_off(),
               S.backoff);
}

/* Track how long `cond` has held; returns seconds (0 when not holding). */
static double held(bool cond, double *since, double now) {
    if (!cond) {
        *since = -1;
        return 0;
    }
    if (*since < 0) *since = now;
    return now - *since;
}

static void tick_step(void) {
    double now = now_sec();
    if (S.lpm_pending && now >= S.lpm_retry_after) lpm_apply(now);
    if (g_cfg.mode == MODE_LPM) { /* no kext, no sensors */
        lpm_watch();
        return;
    }
    bool loaded = kext_is_loaded();

    /* Our own attempt to turn Turbo OFF failed earlier (boot, wake, switch):
     * keep retrying; this is not the user's choice. */
    if (S.own_failure && !g_dry_run) {
        if (now >= S.retry_after) set_turbo(false, "retrying after earlier failure", now, false);
        return;
    }

    /* Kext loaded but the CPU says Turbo is available again (MSR reset). */
    if (!g_dry_run && loaded && loaded == S.kext_seen && !S.turbo_on && !S.cpuid_unreliable && hw_turbo() == 1 &&
        now >= S.retry_after) {
        logmsg("kext loaded but CPU reports Turbo available; reloading");
        bool ok = turbo_disable(true);
        S.kext_seen = loaded = kext_is_loaded();
        if (!ok) {
            S.own_failure = true;
            S.retry_after = now + SWITCH_RETRY_BACKOFF_SEC;
            return;
        }
        if (hw_turbo() == 1) {
            logmsg("WARNING: CPUID still reports Turbo available after reload; ignoring CPUID from now on");
            S.cpuid_unreliable = true;
        }
    }

    /* Someone else (another app, kextunload) changed the kext? */
    if (!g_dry_run && loaded != S.kext_seen) {
        S.kext_seen = loaded;
        S.turbo_on = !loaded;
        S.last_switch = now;
        if (S.turbo_on) S.last_on = now;
        reset_hold_timers();
        S.manual_until = g_cfg.mode == MODE_AUTO ? now + g_cfg.manual_hold : INFINITY;
        S.why = "changed outside this daemon";
        S.why_at = now;
        if (g_cfg.mode == MODE_AUTO)
            logmsg("Turbo turned %s outside this daemon; pausing auto control for %.0fs", S.turbo_on ? "ON" : "OFF",
                   g_cfg.manual_hold);
        else
            logmsg("Turbo turned %s outside this daemon; leaving it until reboot", S.turbo_on ? "ON" : "OFF");
    }

    if (g_cfg.mode != MODE_AUTO) return; /* mode=off needs no sensors */

    readings_t *r = &S.r;
    /* Long gap since the last sample (sleep, stall): conditions measured
     * before it say nothing about now. */
    if (r->valid && now - r->last_t > reseed_gap()) reset_hold_timers();
    if (!sensors_sample(r)) {
        /* An isolated failed read keeps the last readings and timers; only a
         * run of SENSOR_FAIL_LIMIT failures invalidates them. */
        if (++S.sensor_fail < SENSOR_FAIL_LIMIT) return;
        r->valid = false;
        reset_hold_timers();
        if (S.sensor_fail == SENSOR_FAIL_LIMIT) logmsg("WARNING: cannot read CPU temperature from the SMC");
        if (S.sensor_fail >= SENSOR_FAIL_LIMIT && S.turbo_on && now >= S.retry_after)
            set_turbo(false, "no temperature reading (fail-safe)", now, false);
        if (S.sensor_fail % 30 == 0 && g_smc_open) { /* reopen the SMC connection now and then */
            smc_close(&g_smc);
            g_smc_open = false;
        }
        return;
    }
    if (S.sensor_fail >= SENSOR_FAIL_LIMIT) logmsg("SMC readings recovered");
    S.sensor_fail = 0;
    if (!r->power_ok && !S.warned_power && strcmp(g_cfg.power_key, "none")) {
        S.warned_power = true;
        logmsg("WARNING: CPU power key %s unreadable; ON conditions use temperature/fan only", g_cfg.power_key);
    }

    /* Back-off decays when there has been no quick re-trip for a while. */
    if (S.backoff > 0 && now - S.last_retrip >= BACKOFF_DECAY_SEC) {
        S.backoff--;
        S.last_retrip = now;
    }

    if (now - S.last_summary >= SUMMARY_EVERY_SEC) {
        S.last_summary = now;
        logmsg("status: Turbo %s | %s%s", S.turbo_on ? "ON" : "OFF", fmt_readings(r),
               now < S.manual_until ? " | auto paused (manual)" : "");
    }

    if (now < S.retry_after) return;

    if (S.turbo_on) {
        /* C: still at the limit well past the short turbo burst window. */
        bool crit = r->temp >= g_cfg.critical_temp || (S.critical_since >= 0 && r->temp >= g_cfg.critical_temp - 3);
        if (held(crit, &S.critical_since, now) >= g_cfg.critical_sustain) {
            set_turbo(false, "critical temperature", now, true);
            return;
        }
        bool hot_a = r->temp_avg >= g_cfg.off_temp;
        bool hot_b = r->fan_ok && r->fan_avg >= g_cfg.off_fan_pct && r->temp_avg >= g_cfg.off_fan_min_temp;
        /* Hold timers keep counting during min_on and manual hold; only the
         * switch itself waits. */
        double h = held(hot_a || hot_b, &S.hot_since, now);
        if (now < S.manual_until) return;
        if (h >= g_cfg.off_sustain && now - S.last_switch >= g_cfg.min_on)
            set_turbo(false, hot_a ? "hot" : "fans high and hot", now, true);
    } else {
        bool power_low = !r->power_ok || r->power_avg <= g_cfg.on_power;
        bool fan_low = !r->fan_ok || r->fan_avg <= g_cfg.on_fan_pct;
        bool cool = r->temp_avg <= g_cfg.on_temp && fan_low && power_low;
        bool idle = r->temp_avg <= g_cfg.idle_on_temp && (!r->power_ok || r->power_avg <= g_cfg.idle_on_power);
        double hc = held(cool, &S.cool_since, now);
        double hi = held(idle, &S.idle_since, now);
        if (now < S.manual_until || now - S.last_switch < effective_min_off()) return;
        if (hc >= g_cfg.on_sustain) set_turbo(true, "cooled down", now, false);
        else if (hi >= g_cfg.idle_on_sustain) set_turbo(true, "idle and cool (fans ignored)", now, false);
    }
}

/* ----------------------------------------------------------- power events */

static void on_wake(void) {
    S.r.valid = false; /* averages from before sleep are stale */
    reset_hold_timers();
    if (g_cfg.mode == MODE_LPM) { /* Low Power Mode is a saved setting: it survives sleep */
        logmsg("system woke (mode=lpm)");
        return;
    }
    /* Dwell timers are NOT restarted: sleep time counts towards min_off, and a
     * hot wake with Turbo ON can be acted on at once. */
    if (S.turbo_on) {
        logmsg("system woke; Turbo is ON");
        return;
    }
    if (kext_is_loaded() && hw_turbo() == 0 && !S.cpuid_unreliable) {
        logmsg("system woke; Turbo still OFF (CPUID confirms)");
        return;
    }
    logmsg("system woke; re-applying Turbo OFF");
    status_write(now_sec());
    bool ok = turbo_disable_with_retry(true, WAKE_RETRY_MAX_ATTEMPTS, WAKE_RETRY_INTERVAL_SEC);
    S.kext_seen = kext_is_loaded();
    if (!ok) {
        S.own_failure = true; /* tick() keeps retrying */
        S.retry_after = now_sec() + SWITCH_RETRY_BACKOFF_SEC;
    }
}

static void power_callback(void *refcon, io_service_t service, natural_t type, void *arg) {
    (void)refcon;
    (void)service;
    switch (type) {
    case kIOMessageCanSystemSleep:
    case kIOMessageSystemWillSleep:
        IOAllowPowerChange(g_root_port, (long)arg); /* never delay sleep */
        break;
    case kIOMessageSystemHasPoweredOn:
        dispatch_async(g_work_q, ^{
          on_wake();
          status_write(now_sec());
        });
        break;
    default:
        break;
    }
}

static bool register_power(dispatch_queue_t q) {
    g_root_port = IORegisterForSystemPower(NULL, &g_notify_port, power_callback, &g_notifier);
    if (g_root_port == MACH_PORT_NULL) {
        logmsg("ERROR: IORegisterForSystemPower failed");
        return false;
    }
    IONotificationPortSetDispatchQueue(g_notify_port, q);
    return true;
}

/* ------------------------------------------------------------------ main */

/* Read CFBundleIdentifier from <kext>/Contents/Info.plist. */
static bool read_bundle_id(const char *kext_path, char *out, size_t outlen) {
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)kext_path, (CFIndex)strlen(kext_path),
                                                           true);
    if (!url) return false;
    CFDictionaryRef info = CFBundleCopyInfoDictionaryForURL(url);
    CFRelease(url);
    if (!info) return false;
    CFTypeRef v = CFDictionaryGetValue(info, kCFBundleIdentifierKey);
    bool ok = v && CFGetTypeID(v) == CFStringGetTypeID() &&
              CFStringGetCString((CFStringRef)v, out, (CFIndex)outlen, kCFStringEncodingUTF8);
    CFRelease(info);
    return ok;
}

static bool load_config(bool initial, bool quiet) {
    cfg_t c = g_cfg;
    if (initial) cfg_defaults(&c);
    char err[512] = "";
    if (!cfg_load(g_config_path, &c, err, sizeof err)) {
        logmsg("ERROR: config: %s (%s)", err,
               initial ? "falling back to mode=off: Turbo stays OFF until the file is fixed"
                       : "keeping previous settings");
        if (!initial) return false;
        cfg_defaults(&c);
        c.mode = MODE_OFF;
        g_cfg_fallback = true;
    }
    if (g_kext_override) strlcpy(c.kext_path, g_kext_override, sizeof c.kext_path);
    if (!initial && strcmp(c.kext_path, g_cfg.kext_path)) {
        logmsg("kext path change needs a daemon restart; keeping %s", g_cfg.kext_path);
        strlcpy(c.kext_path, g_cfg.kext_path, sizeof c.kext_path);
    }
    g_cfg = c;
    if (initial && !g_check_only) {
        char id[256];
        char lpath[PATH_MAX];
        /* mode=lpm needs no kext; it only unloads one that is loaded. */
        bool warn = !quiet && c.mode != MODE_LPM;
        if (read_bundle_id(c.kext_path, id, sizeof id)) strlcpy(g_bundle_id, id, sizeof g_bundle_id);
        else if (loaded_dtb_kext(id, sizeof id, lpath, sizeof lpath)) {
            strlcpy(g_bundle_id, id, sizeof g_bundle_id);
            if (warn) logmsg("WARNING: cannot read %s; using the loaded kext %s (%s)", c.kext_path, lpath[0] ? lpath : "?", id);
        } else if (warn) logmsg("WARNING: cannot read the bundle id of %s; Turbo cannot be controlled", c.kext_path);
    }
    if (!quiet)
        logmsg("config: mode=%s | OFF: avg>=%gC or (fan>=%g%% & avg>=%gC) for %gs, raw>=%gC for %gs | "
               "ON: avg<=%gC & fan<=%g%% & cpu<=%gW for %gs, or avg<=%gC & cpu<=%gW for %gs | "
               "min_on %gs, min_off %gs (max %gs) | ema %gs, every %gs, temp %s, power %s",
               mode_name(c.mode), c.off_temp, c.off_fan_pct, c.off_fan_min_temp, c.off_sustain,
               c.critical_temp, c.critical_sustain, c.on_temp, c.on_fan_pct, c.on_power, c.on_sustain,
               c.idle_on_temp, c.idle_on_power, c.idle_on_sustain, c.min_on, c.min_off, c.max_min_off,
               c.ema_seconds, c.interval, c.temp_keys, c.power_key);
    return true;
}

/* Apply a reloaded config (SIGHUP). An explicit mode change in the config is
 * newer intent than an earlier manual toggle. */
static void on_reload(int was) {
    double now = now_sec();
    S.r.valid = false;
    reset_hold_timers();
    while (S.backoff > 0 && g_cfg.min_off * pow(2, S.backoff - 1) >= g_cfg.max_min_off) S.backoff--;
    int m = g_cfg.mode;
    bool after_fallback = g_cfg_fallback; /* the file was broken at start; it is valid now */
    g_cfg_fallback = false;
    if (m == was && !after_fallback) return;
    /* -> auto: resume auto control now; -> off: keep Turbo OFF from now on */
    if (m != was) S.manual_until = -INFINITY;
    if (m == MODE_LPM) {
        S.own_failure = false; /* the kext is no longer used */
        lpm_apply(now);
        return;
    }
    if (was == MODE_LPM) {
        /* Turbo OFF through the kext first; Low Power Mode goes back only once
         * that has worked (lpm_apply waits while own_failure is set). */
        set_turbo(false, m == MODE_OFF ? "mode changed from lpm to off" : "mode changed from lpm to auto", now, false);
        lpm_apply(now);
        return;
    }
    if (m == MODE_OFF && m != was && S.turbo_on) set_turbo(false, "mode changed to off", now, false);
    /* Low Power Mode left on by an earlier mode=lpm was kept because of the
     * config error at start: hand it back now. */
    if (after_fallback) lpm_apply(now);
}

/* Start-up, on the work queue before the timer starts. */
static void daemon_start(int attempts, unsigned interval) {
    S.manual_until = -INFINITY;
    S.last_summary = -INFINITY;
    S.last_on = -1;
    S.lpm_seen = -1;
    reset_hold_timers();
    S.last_switch = now_sec();
    S.why = "daemon started";
    S.why_at = S.last_switch;
    if (g_cfg.mode == MODE_LPM) {
        S.kext_seen = kext_is_loaded();
        S.turbo_on = !S.kext_seen;
        lpm_apply(now_sec());
        return;
    }
    /* Start with Turbo OFF. Not a forced reload, so restarting the daemon
     * does not momentarily turn Turbo on. */
    status_write(now_sec()); /* the menu bar app sees the daemon at once, even if the kext is slow */
    bool ok = turbo_disable_with_retry(false, attempts, interval);
    if (ok) logmsg("Turbo OFF at startup (CPUID turbo bit: %d)", hw_turbo());
    S.turbo_on = false;
    S.kext_seen = kext_is_loaded();
    S.own_failure = !ok && !g_dry_run; /* tick() keeps retrying every 30 s */
    S.retry_after = ok ? 0 : now_sec() + SWITCH_RETRY_BACKOFF_SEC;
    S.last_switch = now_sec();
    /* Low Power Mode still on from an earlier mode=lpm: put the user's setting
     * back. Not after a config error: the file may still say lpm. */
    lpm_t saved;
    if (g_cfg_fallback) {
        if (lpm_state_load(&saved)) logmsg("config error: Low Power Mode left as it is until the file is fixed");
    } else {
        lpm_apply(now_sec());
    }
}

/* Write the daemon's state for the menu bar app: key=value lines, replaced
 * atomically. Times are wall-clock epoch seconds; paused_until is -1 for
 * "until reboot" and 0 when not paused. Sensor keys appear only when known. */
static void status_write(double now) {
    if (!g_status_path || g_dry_run) return;
    static bool warned = false;
    char buf[2048];
    size_t n = 0;
#define ST(...)                                                                     \
    do {                                                                            \
        int k_ = snprintf(buf + n, sizeof buf - n, __VA_ARGS__);                    \
        if (k_ > 0) n = (size_t)k_ < sizeof buf - n ? n + (size_t)k_ : sizeof buf - 1; \
    } while (0)
    double wall = (double)time(NULL);
#define EPOCH(t) ((long long)(wall - (now - (t))))
    ST("version=1\npid=%d\nupdated=%lld\ninterval=%g\n", (int)getpid(), (long long)wall, g_cfg.interval);
    ST("mode=%s\nconfig_error=%d\n", mode_name(g_cfg.mode), g_cfg_fallback ? 1 : 0);
    /* hw: CPUID's view, -1 once the daemon has found it unreliable on this Mac. */
    ST("turbo=%s\nhw=%d\nkext=%d\n", S.turbo_on ? "on" : "off", S.cpuid_unreliable ? -1 : hw_turbo(),
       kext_is_loaded() ? 1 : 0);
    ST("why=%s\nsince=%lld\n", S.why ? S.why : "", EPOCH(S.why_at));
    ST("paused_until=%lld\n", isinf(S.manual_until) && S.manual_until > 0 ? -1LL
                              : now < S.manual_until                     ? EPOCH(S.manual_until)
                                                                         : 0LL);
    ST("retrying=%d\n", S.own_failure || g_in_retry ? 1 : 0);
    /* mode=lpm could not turn Low Power Mode on (retrying), or this macOS has no such setting. */
    ST("lpm_error=%d\n", g_cfg.mode == MODE_LPM && (S.lpm_pending || S.lpm_unsupported) ? 1 : 0);
    if (g_cfg.mode == MODE_AUTO && !S.turbo_on) {
        double until = S.last_switch + effective_min_off();
        if (until > now) ST("on_not_before=%lld\n", EPOCH(until));
    }
    if (g_cfg.mode == MODE_AUTO) ST("off_temp=%g\non_temp=%g\n", g_cfg.off_temp, g_cfg.on_temp);
    const readings_t *r = &S.r;
    if (g_cfg.mode == MODE_AUTO && r->valid && now - r->last_t <= reseed_gap()) {
        ST("temp=%.1f\ntemp_avg=%.1f\n", r->temp, r->temp_avg);
        if (r->fan_ok) ST("fan=%.0f\nfan_avg=%.0f\n", r->fan, r->fan_avg);
        if (r->power_ok) ST("power=%.1f\npower_avg=%.1f\n", r->power, r->power_avg);
    }
    int lpm = lpm_active();
    ST("lpm=%d\n", lpm);
    if (lpm == 1) ST("lpm_cap_mhz=%d\n", lpm_cap_mhz());
#undef EPOCH
#undef ST

    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof tmp, "%s.tmp", g_status_path) >= (int)sizeof tmp) return;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
    bool ok = fd >= 0 && fchmod(fd, 0644) == 0 && write(fd, buf, n) == (ssize_t)n;
    if (fd >= 0 && close(fd) != 0) ok = false;
    if (ok && rename(tmp, g_status_path) != 0) ok = false;
    if (!ok) {
        if (!warned) logmsg("WARNING: cannot write %s: %s (menu bar app shows no state)", g_status_path, strerror(errno));
        warned = true;
        unlink(tmp);
    } else {
        warned = false;
    }
}

static void tick(void) {
    tick_step();
    status_write(now_sec());
}

static void start_timer(void) {
    if (g_timer) dispatch_source_cancel(g_timer);
    g_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, g_work_q);
    uint64_t ns = (uint64_t)(g_cfg.interval * NSEC_PER_SEC);
    dispatch_source_set_timer(g_timer, dispatch_time(DISPATCH_TIME_NOW, (int64_t)ns), ns, ns / 10);
    dispatch_source_set_event_handler(g_timer, ^{ tick(); });
    dispatch_resume(g_timer);
}

static int monitor(double interval) {
    g_cfg.interval = interval;
    readings_t r;
    memset(&r, 0, sizeof r);
    printf("%-19s %5s %6s %6s %5s %5s %6s %6s  %s\n", "time", "temp", "key", "avg", "fan%", "avg%", "cpuW", "avgW",
           "turbo");
    for (;;) {
        char ts[32];
        time_t now = time(NULL);
        struct tm tm;
        localtime_r(&now, &tm);
        strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
        int hw = hw_turbo();
        const char *turbo = (hw >= 0 ? hw == 0 : kext_is_loaded()) ? "OFF" : "ON";
        if (sensors_sample(&r)) {
            char fan[8] = "  n/a", fanavg[8] = "  n/a", pw[8] = "   n/a", pwavg[8] = "   n/a";
            if (r.fan_ok) {
                snprintf(fan, sizeof fan, "%5.0f", r.fan);
                snprintf(fanavg, sizeof fanavg, "%5.0f", r.fan_avg);
            }
            if (r.power_ok) {
                snprintf(pw, sizeof pw, "%6.1f", r.power);
                snprintf(pwavg, sizeof pwavg, "%6.1f", r.power_avg);
            }
            printf("%-19s %5.1f %6s %6.1f %s %s %s %s  %s\n", ts, r.temp, r.temp_key, r.temp_avg, fan, fanavg, pw,
                   pwavg, turbo);
        } else {
            printf("%-19s sensor read failed\n", ts);
        }
        if (fflush(stdout) == EOF) return 0; /* reader went away (e.g. piped into head) */
        usleep((useconds_t)(interval * 1e6));
    }
}

#ifndef SIM
static int find_loaded_kext(void) {
    char id[256], path[PATH_MAX];
    if (!loaded_dtb_kext(id, sizeof id, path, sizeof path)) return 1;
    if (!path[0]) {
        fprintf(stderr, "%s is loaded, but its source folder no longer exists\n", id);
        return 3;
    }
    printf("%s\n", path);
    return 0;
}

/* For uninstall.sh: put back the Low Power Mode setting saved by mode=lpm.
 * Run it after stopping the daemon. */
static int restore_lpm(void) {
    lpm_t saved;
    if (!lpm_state_load(&saved)) {
        printf("no saved Low Power Mode setting: nothing to restore\n");
        return 0;
    }
    return lpm_leave() ? 0 : 1;
}

static void usage(FILE *f) {
    fprintf(f,
            "usage: mac-turbo-thermostatd [--config PATH] [--kext PATH] [--once] [--dry-run]\n"
            "       mac-turbo-thermostatd --status\n"
            "       mac-turbo-thermostatd --monitor [SECONDS]\n"
            "       mac-turbo-thermostatd --check-config [--config PATH]\n"
            "       mac-turbo-thermostatd --find-kext\n"
            "       mac-turbo-thermostatd --restore-lpm\n"
            "\n"
            "  (default)       daemon: Turbo OFF at start, then auto control / keep OFF per config;\n"
            "                  mode=lpm: Low Power Mode instead of the kext\n"
            "  --once          turn Turbo OFF (load the kext) and exit\n"
            "  --status        print Turbo state (exit 0 = OFF, 1 = ON); no root needed\n"
            "  --monitor       print temperature / fan / CPU power with the configured averaging\n"
            "  --check-config  validate the settings file and print the effective settings\n"
            "  --dry-run       log kext commands instead of running them\n"
            "  --find-kext     print the path of a loaded DisableTurboBoost kext (exit 1 if none)\n"
            "  --restore-lpm   put back the Low Power Mode setting mode=lpm changed (root; daemon stopped)\n"
            "  --config        settings file (default %s)\n"
            "  --kext          kext path (default %s)\n",
            DEFAULT_CONFIG, DEFAULT_KEXT);
}

int main(int argc, char **argv) {
    bool once = false, status = false, mon = false, check = false, restore = false;
    double mon_interval = 2;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--once")) once = true;
        else if (!strcmp(argv[i], "--status")) status = true;
        else if (!strcmp(argv[i], "--check-config")) check = true;
        else if (!strcmp(argv[i], "--monitor")) {
            mon = true;
            if (i + 1 < argc && atof(argv[i + 1]) > 0) mon_interval = atof(argv[++i]);
        } else if (!strcmp(argv[i], "--dry-run")) g_dry_run = true;
        else if (!strcmp(argv[i], "--find-kext")) return find_loaded_kext();
        else if (!strcmp(argv[i], "--restore-lpm")) restore = true;
        else if (!strcmp(argv[i], "--kext") && i + 1 < argc) g_kext_override = argv[++i];
        else if (!strcmp(argv[i], "--config") && i + 1 < argc) g_config_path = argv[++i];
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage(stdout);
            return 0;
        } else {
            usage(stderr);
            return 2;
        }
    }
    if (g_kext_override && g_kext_override[0] != '/') {
        fprintf(stderr, "--kext needs an absolute path\n");
        return 2;
    }

    if (status) {
        load_config(true, true);
        bool loaded = kext_is_loaded();
        int hw = hw_turbo();
        bool off = hw >= 0 ? hw == 0 : loaded;
        printf("Turbo Boost %s (CPU reports turbo %s; kext %s %s)\n", off ? "OFF" : "ON",
               hw < 0 ? "unknown" : hw ? "available" : "disabled", g_bundle_id[0] ? g_bundle_id : "(unknown)", loaded ? "loaded" : "not loaded");
        int lpm = lpm_active(), cap = lpm_cap_mhz();
        lpm_t saved;
        bool managed = lpm_state_load(&saved);
        char capbuf[48] = "";
        if (lpm == 1 && cap) snprintf(capbuf, sizeof capbuf, " (CPU capped at %d MHz)", cap);
        printf("Low Power Mode %s%s%s\n", lpm < 0 ? "unknown" : lpm ? "ON" : "OFF", capbuf,
               managed ? "; set by mode=lpm, your own setting is restored on a mode change or uninstall" : "");
        return off ? 0 : 1;
    }

    signal(SIGPIPE, SIG_IGN);
    if (check) {
        cfg_t c;
        cfg_defaults(&c);
        char err[512] = "";
        if (!cfg_load(g_config_path, &c, err, sizeof err)) {
            fprintf(stderr, "invalid: %s\n", err);
            return 1;
        }
        g_check_only = true;
        load_config(true, false);
        return 0;
    }
    if (restore) {
        if (geteuid() != 0 && !g_dry_run) {
            fprintf(stderr, "--restore-lpm must run as root\n");
            return 1;
        }
        return restore_lpm();
    }
    load_config(true, mon);
    if (mon) return monitor(mon_interval);

    if (geteuid() != 0 && !g_dry_run) {
        fprintf(stderr, "must run as root (or use --dry-run / --status / --monitor)\n");
        return 1;
    }
    if (g_cfg.mode == MODE_LPM) logmsg("starting (mode=lpm: Low Power Mode, no kext%s)", g_dry_run ? ", dry-run" : "");
    else logmsg("starting (kext: %s [%s]%s)", g_cfg.kext_path, g_bundle_id, g_dry_run ? ", dry-run" : "");

    if (once) g_status_path = NULL; /* no daemon left behind to describe */
    if (once) return turbo_disable_with_retry(false, BOOT_RETRY_MAX_ATTEMPTS, BOOT_RETRY_INTERVAL_SEC) ? 0 : 1;

    g_work_q = dispatch_queue_create("mac-turbo-thermostatd.work", DISPATCH_QUEUE_SERIAL);
    dispatch_queue_t power_q = dispatch_queue_create("mac-turbo-thermostatd.power", DISPATCH_QUEUE_SERIAL);
    if (!register_power(power_q)) return 1;

    dispatch_async(g_work_q, ^{
      daemon_start(BOOT_RETRY_MAX_ATTEMPTS, BOOT_RETRY_INTERVAL_SEC);
      status_write(now_sec());
      start_timer();
    });

    signal(SIGHUP, SIG_IGN);
    dispatch_source_t hup = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGHUP, 0, g_work_q);
    dispatch_source_set_event_handler(hup, ^{
      logmsg("SIGHUP: reloading %s", g_config_path);
      int was = g_cfg.mode;
      if (load_config(false, false)) {
          on_reload(was);
          status_write(now_sec());
          start_timer();
      }
    });
    dispatch_resume(hup);

    /* Stopping the daemon leaves Turbo and Low Power Mode as they are. */
    signal(SIGTERM, SIG_IGN);
    dispatch_source_t term = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(term, ^{
      logmsg("SIGTERM; exiting (Turbo and Low Power Mode left as they are)");
      if (!g_dry_run) unlink(g_status_path); /* the menu bar app then reports the daemon as stopped */
      exit(0);
    });
    dispatch_resume(term);

    dispatch_main();
}
#endif /* SIM */
