#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <inttypes.h>
#include <unistd.h>
#include <fcntl.h>
#include <glob.h>
#include <signal.h>
#include <errno.h>
#include <time.h>

#include <systemd/sd-bus.h>

#define DEFAULT_THRESHOLD_CPU 10.0
#define DEFAULT_THRESHOLD_GPU 20.0
#define DEFAULT_POLL_SECS     5
#define DEFAULT_HOLD_SECS     60
#define MAX_SECS              86400

#ifndef DRM_CLASS_DIR
#define DRM_CLASS_DIR "/sys/class/drm"
#endif

static volatile sig_atomic_t g_running = 1;

static void sighandler(int sig)
{
    (void)sig;
    g_running = 0;
}

/* ── CPU monitoring via /proc/stat ──────────────────────────────────── */

struct cpu_stat {
    uint64_t idle;
    uint64_t total;
};

static int cpu_read_stat(struct cpu_stat *out)
{
    FILE *fp = fopen("/proc/stat", "r");
    if (!fp) return -1;

    char line[512];
    if (!fgets(line, sizeof(line), fp)) {
        fclose(fp);
        return -1;
    }
    fclose(fp);

    unsigned long long user = 0, nice = 0, system = 0, idle2 = 0;
    unsigned long long iowait = 0, irq = 0, softirq = 0, steal = 0;
    if (sscanf(line, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
               &user, &nice, &system, &idle2, &iowait, &irq, &softirq, &steal) < 4)
        return -1;

    out->idle  = idle2 + iowait;
    out->total = user + nice + system + idle2 + iowait + irq + softirq + steal;
    return 0;
}

/* Average usage since the previous call, or -1.0 if unavailable. */
static double cpu_usage_since(struct cpu_stat *prev, int *have_prev)
{
    struct cpu_stat now;

    if (cpu_read_stat(&now) < 0) {
        *have_prev = 0;
        return -1.0;
    }

    double usage = -1.0;
    if (*have_prev && now.total > prev->total) {
        /* iowait may decrease, so the idle delta can be negative */
        uint64_t di = now.idle > prev->idle ? now.idle - prev->idle : 0;
        uint64_t dt = now.total - prev->total;
        usage = di < dt ? 100.0 * (1.0 - (double)di / (double)dt) : 0.0;
    }

    *prev = now;
    *have_prev = 1;
    return usage;
}

/* ── GPU VRAM monitoring via sysfs ──────────────────────────────────── */

static int read_sysfs_u64(const char *dir, const char *name, uint64_t *out)
{
    char path[512];
    int n = snprintf(path, sizeof(path), "%s/device/%s", dir, name);
    if (n < 0 || (size_t)n >= sizeof(path)) return -1;

    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    int ok = fscanf(fp, "%" SCNu64, out) == 1;
    fclose(fp);
    return ok ? 0 : -1;
}

/* Usage of the card with the most VRAM, or -1.0 if there is none. Smaller
 * cards are ignored: an iGPU's small VRAM carve-out is often nearly full
 * even when the system is idle. */
static double gpu_vram_usage(void)
{
    glob_t g;
    if (glob(DRM_CLASS_DIR "/card[0-9]*", 0, NULL, &g) != 0)
        return -1.0;

    uint64_t best_total = 0;
    double   best_pct   = -1.0;

    for (size_t i = 0; i < g.gl_pathc; i++) {
        uint64_t used, total;
        if (read_sysfs_u64(g.gl_pathv[i], "mem_info_vram_used", &used) < 0 ||
            read_sysfs_u64(g.gl_pathv[i], "mem_info_vram_total", &total) < 0 ||
            total == 0)
            continue;

        double pct = 100.0 * (double)used / (double)total;
        if (total > best_total || (total == best_total && pct > best_pct)) {
            best_total = total;
            best_pct   = pct;
        }
    }

    globfree(&g);
    return best_pct;
}

/* ── systemd inhibitor ──────────────────────────────────────────────── */

static int g_inhibit_fd = -1;

/* The lock lives as long as the fd, independent of the bus connection. So
 * connect only when needed; a bus that is down is simply retried next poll. */
static int do_inhibit(void)
{
    if (g_inhibit_fd >= 0)
        return 0;

    sd_bus *bus = NULL;
    sd_bus_message *msg = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    int fd = -1;

    int r = sd_bus_open_system(&bus);
    if (r < 0) {
        fprintf(stderr, "[systemd] bus open failed: %s\n", strerror(-r));
        return -1;
    }

    r = sd_bus_call_method(
        bus,
        "org.freedesktop.login1",
        "/org/freedesktop/login1",
        "org.freedesktop.login1.Manager",
        "Inhibit",
        &err, &msg,
        "ssss",
        "sleep", "inhibit-standby",
        "CPU/GPU above threshold", "block");
    if (r >= 0)
        r = sd_bus_message_read(msg, "h", &fd);
    if (r >= 0) {
        /* fd belongs to msg and is closed with it, so keep a duplicate */
        g_inhibit_fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        if (g_inhibit_fd < 0)
            r = -errno;
    }

    if (r < 0)
        fprintf(stderr, "[systemd] Inhibit failed: %s\n",
                err.message ? err.message : strerror(-r));
    else
        fprintf(stderr, "[systemd] Standby inhibited (fd=%d)\n", g_inhibit_fd);

    sd_bus_error_free(&err);
    sd_bus_message_unref(msg);
    sd_bus_flush_close_unref(bus);
    return r < 0 ? -1 : 0;
}

static void do_uninhibit(void)
{
    if (g_inhibit_fd >= 0) {
        close(g_inhibit_fd);
        g_inhibit_fd = -1;
        fprintf(stderr, "[systemd] Standby uninhibited\n");
    }
}

/* ── Main ───────────────────────────────────────────────────────────── */

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s [options]\n"
        "\n"
        "  -tc, --threshold-cpu PERCENT   CPU threshold (default: %.0f)\n"
        "  -tg, --threshold-gpu PERCENT   GPU VRAM threshold (default: %.0f)\n"
        "  -t,  --threshold PERCENT       shorthand: sets both CPU and GPU\n"
        "  -p,  --poll SECONDS            poll interval (default: %d)\n"
        "  -H,  --hold SECONDS            keep inhibiting this long after load drops (default: %d)\n"
        "  -h,  --help                    show this help\n",
        prog, DEFAULT_THRESHOLD_CPU, DEFAULT_THRESHOLD_GPU, DEFAULT_POLL_SECS,
        DEFAULT_HOLD_SECS);
}

static int parse_percent(const char *s, double *out)
{
    char *end;
    double v = strtod(s, &end);
    if (end == s || *end != '\0' || !(v >= 0.0 && v <= 100.0)) return -1;
    *out = v;
    return 0;
}

static int parse_secs(const char *s, long min, int *out)
{
    char *end;
    long v = strtol(s, &end, 10);
    if (end == s || *end != '\0' || v < min || v > MAX_SECS) return -1;
    *out = (int)v;
    return 0;
}

static int is_opt(const char *arg, const char *shrt, const char *lng)
{
    return strcmp(arg, shrt) == 0 || strcmp(arg, lng) == 0;
}

static double now_secs(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

int main(int argc, char *argv[])
{
    double threshold_cpu = DEFAULT_THRESHOLD_CPU;
    double threshold_gpu = DEFAULT_THRESHOLD_GPU;
    int    poll_secs     = DEFAULT_POLL_SECS;
    int    hold_secs     = DEFAULT_HOLD_SECS;

    for (int i = 1; i < argc; i++) {
        const char *opt = argv[i];

        if (is_opt(opt, "-h", "--help")) {
            usage(argv[0]);
            return 0;
        }

        int is_cpu  = is_opt(opt, "-tc", "--threshold-cpu");
        int is_gpu  = is_opt(opt, "-tg", "--threshold-gpu");
        int is_both = is_opt(opt, "-t",  "--threshold");
        int is_poll = is_opt(opt, "-p",  "--poll");
        int is_hold = is_opt(opt, "-H",  "--hold");

        if (!is_cpu && !is_gpu && !is_both && !is_poll && !is_hold) {
            fprintf(stderr, "Unknown option: %s\n", opt);
            usage(argv[0]);
            return 1;
        }
        if (i + 1 >= argc) {
            fprintf(stderr, "Missing value for %s\n", opt);
            return 1;
        }

        const char *val = argv[++i];
        int r = 0;
        if (is_cpu || is_both) r |= parse_percent(val, &threshold_cpu);
        if (is_gpu || is_both) r |= parse_percent(val, &threshold_gpu);
        if (is_poll)           r |= parse_secs(val, 1, &poll_secs);
        if (is_hold)           r |= parse_secs(val, 0, &hold_secs);
        if (r != 0) {
            fprintf(stderr, "Invalid value for %s: %s\n", opt, val);
            return 1;
        }
    }

    fprintf(stderr, "[config] cpu_threshold=%.1f%% gpu_threshold=%.1f%% poll=%ds hold=%ds\n",
            threshold_cpu, threshold_gpu, poll_secs, hold_secs);

    signal(SIGINT,  sighandler);
    signal(SIGTERM, sighandler);

    if (gpu_vram_usage() < 0.0)
        fprintf(stderr, "[gpu] no card with VRAM info found, monitoring CPU only\n");

    fprintf(stderr, "[main] monitoring started (Ctrl+C to stop)\n");

    struct cpu_stat cpu_prev;
    int have_prev = 0;
    double last_exceed = 0.0;

    cpu_usage_since(&cpu_prev, &have_prev);

    while (g_running) {
        /* Wait first: CPU usage is the average over the poll interval. */
        for (int i = 0; i < poll_secs && g_running; i++)
            sleep(1);
        if (!g_running)
            break;

        double cpu = cpu_usage_since(&cpu_prev, &have_prev);
        double gpu = gpu_vram_usage();

        fprintf(stderr, "[poll]");
        if (cpu >= 0.0)
            fprintf(stderr, " cpu=%.1f%% (threshold %.1f%%)", cpu, threshold_cpu);
        else
            fprintf(stderr, " cpu=n/a");
        if (gpu >= 0.0)
            fprintf(stderr, " gpu=%.1f%% (threshold %.1f%%)", gpu, threshold_gpu);
        fprintf(stderr, "\n");

        int exceed = (cpu >= 0.0 && cpu >= threshold_cpu) ||
                     (gpu >= 0.0 && gpu >= threshold_gpu);

        if (exceed) {
            last_exceed = now_secs();
            do_inhibit();
        } else if (now_secs() - last_exceed >= hold_secs) {
            do_uninhibit();
        }
    }

    do_uninhibit();

    fprintf(stderr, "[main] exited\n");
    return 0;
}
