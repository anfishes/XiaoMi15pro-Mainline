/*
 * haotian-power-profilesd: Native SM8750 D-Bus PowerProfiles daemon
 * Implements org.freedesktop.UPower.PowerProfiles and net.hadess.PowerProfiles
 * for Denial Shell quick settings and standard Linux clients on Xiaomi 15 Pro (haotian).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <systemd/sd-bus.h>
#include <unistd.h>

#define UPOWER_BUS   "org.freedesktop.UPower.PowerProfiles"
#define UPOWER_PATH  "/org/freedesktop/UPower/PowerProfiles"
#define HADESS_BUS   "net.hadess.PowerProfiles"
#define HADESS_PATH  "/net/hadess/PowerProfiles"

#define STATE_DIR    "/var/lib/haotian-power-profiles"
#define STATE_FILE   "/var/lib/haotian-power-profiles/profile"

#define MAX_HOLDS 32

typedef enum {
    PROF_POWER_SAVER = 0,
    PROF_BALANCED = 1,
    PROF_PERFORMANCE = 2,
} profile_t;

typedef struct {
    bool active;
    uint32_t cookie;
    profile_t profile;
    char reason[128];
    char app_id[128];
    char sender[128];
} hold_t;

static volatile sig_atomic_t g_stop = 0;
static profile_t g_user_profile = PROF_BALANCED;
static profile_t g_effective_profile = PROF_BALANCED;
static bool g_battery_aware = false;
static uint32_t g_next_cookie = 1;
static hold_t g_holds[MAX_HOLDS];

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static const char *profile_name(profile_t p) {
    switch (p) {
    case PROF_POWER_SAVER: return "power-saver";
    case PROF_PERFORMANCE: return "performance";
    case PROF_BALANCED:
    default:
        return "balanced";
    }
}

static bool parse_profile(const char *s, profile_t *out) {
    if (!s) return false;
    if (strcmp(s, "power-saver") == 0) { *out = PROF_POWER_SAVER; return true; }
    if (strcmp(s, "balanced") == 0)    { *out = PROF_BALANCED;    return true; }
    if (strcmp(s, "performance") == 0) { *out = PROF_PERFORMANCE; return true; }
    return false;
}

static bool read_long_file(const char *path, long *out) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    long v = 0;
    bool ok = (fscanf(f, "%ld", &v) == 1);
    fclose(f);
    if (ok) *out = v;
    return ok;
}

static bool write_str_file(const char *path, const char *val) {
    FILE *f = fopen(path, "w");
    if (!f) return false;
    bool ok = (fputs(val, f) >= 0);
    if (fclose(f) != 0) ok = false;
    return ok;
}

static bool write_long_file(const char *path, long val) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%ld\n", val);
    return write_str_file(path, buf);
}

static void set_cpu_boost(bool enable) {
    const char *v = enable ? "1\n" : "0\n";
    write_str_file("/sys/devices/system/cpu/cpufreq/boost", v);
    write_str_file("/sys/devices/system/cpu/cpufreq/policy6/boost", v);
}

static void apply_cpufreq_policy(const char *policy, const char *gov,
                                 long target_min, long target_max) {
    char p_cmin[128], p_cmax[128], p_smin[128], p_smax[128], p_gov[128];
    snprintf(p_cmin, sizeof(p_cmin), "/sys/devices/system/cpu/cpufreq/%s/cpuinfo_min_freq", policy);
    snprintf(p_cmax, sizeof(p_cmax), "/sys/devices/system/cpu/cpufreq/%s/cpuinfo_max_freq", policy);
    snprintf(p_smin, sizeof(p_smin), "/sys/devices/system/cpu/cpufreq/%s/scaling_min_freq", policy);
    snprintf(p_smax, sizeof(p_smax), "/sys/devices/system/cpu/cpufreq/%s/scaling_max_freq", policy);
    snprintf(p_gov,  sizeof(p_gov),  "/sys/devices/system/cpu/cpufreq/%s/scaling_governor", policy);

    long hw_min = 0, hw_max = 0;
    if (!read_long_file(p_cmin, &hw_min) || !read_long_file(p_cmax, &hw_max))
        return;

    long min_f = (target_min > 0) ? target_min : hw_min;
    long max_f = (target_max > 0) ? target_max : hw_max;
    if (min_f < hw_min) min_f = hw_min;
    if (max_f > hw_max) max_f = hw_max;
    if (min_f > max_f) min_f = max_f;

    /* Set governor first, then relax min->hw_min, set max, then set target min to avoid EINVAL */
    write_str_file(p_gov, gov);
    write_long_file(p_smin, hw_min);
    write_long_file(p_smax, max_f);
    write_long_file(p_smin, min_f);
}

static void apply_devfreq(const char *dev, const char *gov,
                          long min_freq, long max_freq, long fixed_freq) {
    char p_gov[128], p_min[128], p_max[128], p_set[128];
    snprintf(p_gov, sizeof(p_gov), "/sys/class/devfreq/%s/governor", dev);
    snprintf(p_min, sizeof(p_min), "/sys/class/devfreq/%s/min_freq", dev);
    snprintf(p_max, sizeof(p_max), "/sys/class/devfreq/%s/max_freq", dev);
    snprintf(p_set, sizeof(p_set), "/sys/class/devfreq/%s/userspace/set_freq", dev);

    /* Relax min -> 0 first so raising/lowering max never returns EINVAL */
    write_long_file(p_min, 0);
    write_long_file(p_max, max_freq);
    write_long_file(p_min, min_freq);
    write_str_file(p_gov, gov);
    if (strcmp(gov, "userspace") == 0 && fixed_freq > 0) {
        write_long_file(p_set, fixed_freq);
    }
}

static void apply_hardware_profile(profile_t p) {
    switch (p) {
    case PROF_POWER_SAVER:
        /* Relax policy6 below boost ceiling before disabling boost */
        apply_cpufreq_policy("policy6", "schedutil", 0, 2246400);
        set_cpu_boost(false);
        apply_cpufreq_policy("policy0", "schedutil", 0, 1996800);
        apply_cpufreq_policy("policy6", "schedutil", 0, 2246400);
        apply_devfreq("3d00000.gpu", "simple_ondemand", 160000000L, 660000000L, 0);
        apply_devfreq("1d84000.ufs", "simple_ondemand", 100000000L, 403000000L, 0);
        break;
    case PROF_PERFORMANCE:
        /* Full-throttle mode (for external cooling clip):
         * Unlock SM8750 4.32 GHz boost, lock Oryon-M @ 3.53 GHz, Oryon-L @ 4.32 GHz,
         * Adreno 830 GPU @ 1.10 GHz, UFS 4.0 @ 403 MHz (hardware thermal trips remain active). */
        set_cpu_boost(true);
        apply_cpufreq_policy("policy0", "performance", 3532800, 3532800);
        apply_cpufreq_policy("policy6", "performance", 4320000, 4320000);
        apply_devfreq("3d00000.gpu", "userspace", 1100000000L, 1100000000L, 1100000000L);
        apply_devfreq("1d84000.ufs", "userspace", 403000000L, 403000000L, 403000000L);
        break;
    case PROF_BALANCED:
    default:
        /* Relax policy6 to stock 4.09 GHz before disabling boost */
        apply_cpufreq_policy("policy6", "schedutil", 0, 4089600);
        set_cpu_boost(false);
        apply_cpufreq_policy("policy0", "schedutil", 0, 0);
        apply_cpufreq_policy("policy6", "schedutil", 0, 4089600);
        apply_devfreq("3d00000.gpu", "simple_ondemand", 160000000L, 1100000000L, 0);
        apply_devfreq("1d84000.ufs", "simple_ondemand", 100000000L, 403000000L, 0);
        break;
    }
    fprintf(stderr, "haotian-power-profilesd: applied profile=%s\n", profile_name(p));
}

static void save_user_profile(profile_t p) {
    mkdir(STATE_DIR, 0755);
    char buf[32];
    snprintf(buf, sizeof(buf), "%s\n", profile_name(p));
    write_str_file(STATE_FILE, buf);
}

static void load_user_profile(void) {
    FILE *f = fopen(STATE_FILE, "r");
    if (!f) return;
    char buf[64] = {0};
    if (fgets(buf, sizeof(buf), f)) {
        char *nl = strchr(buf, '\n');
        if (nl) *nl = '\0';
        profile_t p;
        if (parse_profile(buf, &p)) {
            g_user_profile = p;
        }
    }
    fclose(f);
}

static profile_t compute_effective_profile(void) {
    bool has_perf = false;
    bool has_saver = false;
    for (int i = 0; i < MAX_HOLDS; i++) {
        if (!g_holds[i].active) continue;
        if (g_holds[i].profile == PROF_PERFORMANCE) has_perf = true;
        if (g_holds[i].profile == PROF_POWER_SAVER) has_saver = true;
    }
    if (has_perf) return PROF_PERFORMANCE;
    if (has_saver) return PROF_POWER_SAVER;
    return g_user_profile;
}

static void emit_profile_changed(sd_bus *bus) {
    sd_bus_emit_properties_changed(bus, UPOWER_PATH, UPOWER_BUS, "ActiveProfile", "ActiveProfileHolds", NULL);
    sd_bus_emit_properties_changed(bus, HADESS_PATH, HADESS_BUS, "ActiveProfile", "ActiveProfileHolds", NULL);
}

static void update_effective_profile(sd_bus *bus, bool force_apply) {
    profile_t next = compute_effective_profile();
    if (force_apply || next != g_effective_profile) {
        g_effective_profile = next;
        apply_hardware_profile(g_effective_profile);
        if (bus) emit_profile_changed(bus);
    }
}

static int prop_get_active_profile(sd_bus *bus, const char *path, const char *iface,
                                   const char *prop, sd_bus_message *reply,
                                   void *userdata, sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
    return sd_bus_message_append(reply, "s", profile_name(g_effective_profile));
}

static int prop_set_active_profile(sd_bus *bus, const char *path, const char *iface,
                                   const char *prop, sd_bus_message *value,
                                   void *userdata, sd_bus_error *err) {
    (void)path; (void)iface; (void)prop; (void)userdata;
    const char *s = NULL;
    int r = sd_bus_message_read(value, "s", &s);
    if (r < 0) return r;

    profile_t p;
    if (!parse_profile(s, &p)) {
        return sd_bus_error_setf(err, SD_BUS_ERROR_INVALID_ARGS,
                                 "Invalid profile '%s'", s ? s : "");
    }

    /* Release active holds when user explicitly switches profile, matching PPD behavior */
    for (int i = 0; i < MAX_HOLDS; i++) {
        if (g_holds[i].active) {
            uint32_t cookie = g_holds[i].cookie;
            g_holds[i].active = false;
            sd_bus_emit_signal(bus, UPOWER_PATH, UPOWER_BUS, "ProfileReleased", "u", cookie);
            sd_bus_emit_signal(bus, HADESS_PATH, HADESS_BUS, "ProfileReleased", "u", cookie);
        }
    }

    g_user_profile = p;
    save_user_profile(p);
    update_effective_profile(bus, true);
    return 1;
}

static int prop_get_empty_str(sd_bus *bus, const char *path, const char *iface,
                              const char *prop, sd_bus_message *reply,
                              void *userdata, sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
    return sd_bus_message_append(reply, "s", "");
}

static int prop_get_version(sd_bus *bus, const char *path, const char *iface,
                            const char *prop, sd_bus_message *reply,
                            void *userdata, sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
    return sd_bus_message_append(reply, "s", "0.30");
}

static int prop_get_battery_aware(sd_bus *bus, const char *path, const char *iface,
                                  const char *prop, sd_bus_message *reply,
                                  void *userdata, sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
    return sd_bus_message_append(reply, "b", g_battery_aware ? 1 : 0);
}

static int prop_set_battery_aware(sd_bus *bus, const char *path, const char *iface,
                                  const char *prop, sd_bus_message *value,
                                  void *userdata, sd_bus_error *err) {
    (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
    int b = 0;
    int r = sd_bus_message_read(value, "b", &b);
    if (r < 0) return r;
    g_battery_aware = (b != 0);
    sd_bus_emit_properties_changed(bus, UPOWER_PATH, UPOWER_BUS, "BatteryAware", NULL);
    return 1;
}

static int append_profile_dict(sd_bus_message *m, const char *name) {
    int r = sd_bus_message_open_container(m, 'a', "{sv}");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "{sv}", "Profile", "s", name);
    if (r < 0) return r;
    r = sd_bus_message_append(m, "{sv}", "CpuDriver", "s", "cpufreq");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "{sv}", "Driver", "s", "haotian-sm8750");
    if (r < 0) return r;
    return sd_bus_message_close_container(m);
}

static int prop_get_profiles(sd_bus *bus, const char *path, const char *iface,
                             const char *prop, sd_bus_message *reply,
                             void *userdata, sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
    int r = sd_bus_message_open_container(reply, 'a', "a{sv}");
    if (r < 0) return r;
    const char *names[3] = { "power-saver", "balanced", "performance" };
    for (int i = 0; i < 3; i++) {
        r = append_profile_dict(reply, names[i]);
        if (r < 0) return r;
    }
    return sd_bus_message_close_container(reply);
}

static int prop_get_actions(sd_bus *bus, const char *path, const char *iface,
                            const char *prop, sd_bus_message *reply,
                            void *userdata, sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
    int r = sd_bus_message_open_container(reply, 'a', "s");
    if (r < 0) return r;
    return sd_bus_message_close_container(reply);
}

static int prop_get_actions_info(sd_bus *bus, const char *path, const char *iface,
                                 const char *prop, sd_bus_message *reply,
                                 void *userdata, sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
    int r = sd_bus_message_open_container(reply, 'a', "a{sv}");
    if (r < 0) return r;
    return sd_bus_message_close_container(reply);
}

static int prop_get_holds(sd_bus *bus, const char *path, const char *iface,
                          const char *prop, sd_bus_message *reply,
                          void *userdata, sd_bus_error *err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
    int r = sd_bus_message_open_container(reply, 'a', "a{sv}");
    if (r < 0) return r;
    for (int i = 0; i < MAX_HOLDS; i++) {
        if (!g_holds[i].active) continue;
        r = sd_bus_message_open_container(reply, 'a', "{sv}");
        if (r < 0) return r;
        sd_bus_message_append(reply, "{sv}", "ApplicationId", "s", g_holds[i].app_id);
        sd_bus_message_append(reply, "{sv}", "Profile", "s", profile_name(g_holds[i].profile));
        sd_bus_message_append(reply, "{sv}", "Reason", "s", g_holds[i].reason);
        r = sd_bus_message_close_container(reply);
        if (r < 0) return r;
    }
    return sd_bus_message_close_container(reply);
}

static int method_hold_profile(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    sd_bus *bus = (sd_bus *)userdata;
    const char *prof = NULL, *reason = NULL, *app_id = NULL;
    int r = sd_bus_message_read(m, "sss", &prof, &reason, &app_id);
    if (r < 0) return r;

    profile_t p;
    if (!parse_profile(prof, &p) || p == PROF_BALANCED) {
        return sd_bus_error_setf(err, SD_BUS_ERROR_INVALID_ARGS,
                                 "Only 'power-saver' or 'performance' may be held");
    }

    int slot = -1;
    for (int i = 0; i < MAX_HOLDS; i++) {
        if (!g_holds[i].active) { slot = i; break; }
    }
    if (slot < 0) {
        return sd_bus_error_setf(err, SD_BUS_ERROR_LIMITS_EXCEEDED, "Too many profile holds");
    }

    const char *sender = sd_bus_message_get_sender(m);
    g_holds[slot].active = true;
    g_holds[slot].cookie = g_next_cookie++;
    g_holds[slot].profile = p;
    snprintf(g_holds[slot].reason, sizeof(g_holds[slot].reason), "%s", reason ? reason : "");
    snprintf(g_holds[slot].app_id, sizeof(g_holds[slot].app_id), "%s", app_id ? app_id : "");
    snprintf(g_holds[slot].sender, sizeof(g_holds[slot].sender), "%s", sender ? sender : "");

    update_effective_profile(bus, false);
    emit_profile_changed(bus);
    return sd_bus_reply_method_return(m, "u", g_holds[slot].cookie);
}

static int method_release_profile(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    sd_bus *bus = (sd_bus *)userdata;
    uint32_t cookie = 0;
    int r = sd_bus_message_read(m, "u", &cookie);
    if (r < 0) return r;

    for (int i = 0; i < MAX_HOLDS; i++) {
        if (g_holds[i].active && g_holds[i].cookie == cookie) {
            g_holds[i].active = false;
            update_effective_profile(bus, false);
            emit_profile_changed(bus);
            return sd_bus_reply_method_return(m, "");
        }
    }
    return sd_bus_error_setf(err, SD_BUS_ERROR_INVALID_ARGS, "Unknown cookie %u", cookie);
}

static int method_set_action_enabled(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)userdata;
    const char *action = NULL;
    int enabled = 0;
    int r = sd_bus_message_read(m, "sb", &action, &enabled);
    if (r < 0) return r;
    return sd_bus_error_setf(err, SD_BUS_ERROR_INVALID_ARGS,
                             "Unknown action '%s'", action ? action : "");
}

static const sd_bus_vtable upower_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("HoldProfile", "sss", "u", method_hold_profile, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("ReleaseProfile", "u", "", method_release_profile, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("SetActionEnabled", "sb", "", method_set_action_enabled, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL("ProfileReleased", "u", 0),
    SD_BUS_WRITABLE_PROPERTY("ActiveProfile", "s", prop_get_active_profile, prop_set_active_profile, 0,
                             SD_BUS_VTABLE_UNPRIVILEGED | SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("PerformanceInhibited", "s", prop_get_empty_str, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("PerformanceDegraded", "s", prop_get_empty_str, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Profiles", "aa{sv}", prop_get_profiles, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("Actions", "as", prop_get_actions, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("ActionsInfo", "aa{sv}", prop_get_actions_info, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("ActiveProfileHolds", "aa{sv}", prop_get_holds, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_WRITABLE_PROPERTY("BatteryAware", "b", prop_get_battery_aware, prop_set_battery_aware, 0,
                             SD_BUS_VTABLE_UNPRIVILEGED | SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Version", "s", prop_get_version, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_VTABLE_END
};

static const sd_bus_vtable hadess_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("HoldProfile", "sss", "u", method_hold_profile, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("ReleaseProfile", "u", "", method_release_profile, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL("ProfileReleased", "u", 0),
    SD_BUS_WRITABLE_PROPERTY("ActiveProfile", "s", prop_get_active_profile, prop_set_active_profile, 0,
                             SD_BUS_VTABLE_UNPRIVILEGED | SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("PerformanceInhibited", "s", prop_get_empty_str, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("PerformanceDegraded", "s", prop_get_empty_str, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Profiles", "aa{sv}", prop_get_profiles, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("Actions", "as", prop_get_actions, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("ActiveProfileHolds", "aa{sv}", prop_get_holds, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Version", "s", prop_get_version, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_VTABLE_END
};

int main(void) {
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    load_user_profile();
    g_effective_profile = g_user_profile;
    apply_hardware_profile(g_effective_profile);

    sd_bus *bus = NULL;
    sd_bus_slot *slot_up = NULL;
    sd_bus_slot *slot_hd = NULL;

    int r = sd_bus_open_system(&bus);
    if (r < 0) {
        fprintf(stderr, "haotian-power-profilesd: failed to connect to system bus: %s\n", strerror(-r));
        return 1;
    }

    r = sd_bus_add_object_vtable(bus, &slot_up, UPOWER_PATH, UPOWER_BUS, upower_vtable, bus);
    if (r < 0) {
        fprintf(stderr, "haotian-power-profilesd: failed to add UPower vtable: %s\n", strerror(-r));
        goto fail;
    }

    r = sd_bus_add_object_vtable(bus, &slot_hd, HADESS_PATH, HADESS_BUS, hadess_vtable, bus);
    if (r < 0) {
        fprintf(stderr, "haotian-power-profilesd: failed to add hadess vtable: %s\n", strerror(-r));
        goto fail;
    }

    r = sd_bus_request_name(bus, UPOWER_BUS, 0);
    if (r < 0) {
        fprintf(stderr, "haotian-power-profilesd: failed to acquire %s: %s\n", UPOWER_BUS, strerror(-r));
        goto fail;
    }

    r = sd_bus_request_name(bus, HADESS_BUS, 0);
    if (r < 0) {
        fprintf(stderr, "haotian-power-profilesd: warning: failed to acquire %s: %s\n", HADESS_BUS, strerror(-r));
    }

    fprintf(stderr, "haotian-power-profilesd: ready on system bus (profile=%s)\n",
            profile_name(g_effective_profile));

    while (!g_stop) {
        r = sd_bus_process(bus, NULL);
        if (r < 0) {
            fprintf(stderr, "haotian-power-profilesd: bus error: %s\n", strerror(-r));
            break;
        }
        if (r > 0) continue;
        r = sd_bus_wait(bus, 1000000);
        if (r < 0 && r != -EINTR) {
            fprintf(stderr, "haotian-power-profilesd: wait error: %s\n", strerror(-r));
            break;
        }
    }

    sd_bus_slot_unref(slot_hd);
    sd_bus_slot_unref(slot_up);
    sd_bus_unref(bus);
    return 0;

fail:
    sd_bus_slot_unref(slot_hd);
    sd_bus_slot_unref(slot_up);
    sd_bus_unref(bus);
    return 1;
}
