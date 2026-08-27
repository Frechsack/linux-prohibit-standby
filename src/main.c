#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>

#include <systemd/sd-bus.h>

#define DEFAULT_THRESHOLD_CPU 10.0
#define DEFAULT_THRESHOLD_GPU 20.0
#define DEFAULT_POLL_SECS     5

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

    unsigned long long user, nice, system, idle2, iowait, irq, softirq, steal;
    if (sscanf(line, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
               &user, &nice, &system, &idle2, &iowait, &irq, &softirq, &steal) < 4)
        return -1;

    out->idle  = idle2 + iowait;
    out->total = user + nice + system + idle2 + iowait + irq + softirq + steal;
    return 0;
}

static double cpu_read_usage(void)
{
    struct cpu_stat s1, s2;

    if (cpu_read_stat(&s1) < 0) return -1.0;
    usleep(200000);
    if (cpu_read_stat(&s2) < 0) return -1.0;

    uint64_t dt = s2.total - s1.total;
    uint64_t di = s2.idle  - s1.idle;
    if (dt == 0) return 0.0;
    return 100.0 * (1.0 - (double)di / (double)dt);
}

/* ── GPU VRAM monitoring via sysfs ──────────────────────────────────── */

static uint64_t read_sysfs_u64(const char *path)
{
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;
    uint64_t v = 0;
    fscanf(fp, "%lu", &v);
    fclose(fp);
    return v;
}

static int gpu_query_usage(double *out_pct)
{
    *out_pct = 0.0;

    uint64_t used  = read_sysfs_u64("/sys/class/drm/card1/device/mem_info_vram_used");
    uint64_t total = read_sysfs_u64("/sys/class/drm/card1/device/mem_info_vram_total");

    if (total == 0) return -1;

    *out_pct = 100.0 * (double)used / (double)total;
    fprintf(stderr, "[gpu] VRAM: %.1f%% used (%lu / %lu MiB)\n",
            *out_pct,
            (unsigned long)(used / (1024 * 1024)),
            (unsigned long)(total / (1024 * 1024)));
    return 0;
}

/* ── systemd inhibitor ──────────────────────────────────────────────── */

static sd_bus *g_bus = NULL;

static int systemd_inhibit_init(void)
{
    return sd_bus_open_system(&g_bus);
}

static void systemd_inhibit_done(void)
{
    if (g_bus) {
        sd_bus_unref(g_bus);
        g_bus = NULL;
    }
}

static int g_inhibit_fd = -1;

static int do_inhibit(void)
{
    if (g_inhibit_fd >= 0)
        return 0;
    if (!g_bus) return -1;

    sd_bus_message *msg = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;

    int r = sd_bus_call_method(
        g_bus,
        "org.freedesktop.login1",
        "/org/freedesktop/login1",
        "org.freedesktop.login1.Manager",
        "Inhibit",
        &err, &msg,
        "ssss",
        "sleep", "inhibit-standby",
        "CPU/GPU above threshold", "block");

    if (r < 0) {
        fprintf(stderr, "[systemd] Inhibit failed: %s\n", err.message);
        sd_bus_error_free(&err);
        sd_bus_message_unref(msg);
        return -1;
    }

    sd_bus_message_read(msg, "h", &g_inhibit_fd);
    sd_bus_message_unref(msg);
    sd_bus_error_free(&err);

    fprintf(stderr, "[systemd] Standby inhibited (fd=%d)\n", g_inhibit_fd);
    return 0;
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
        "  -h,  --help                    show this help\n",
        prog, DEFAULT_THRESHOLD_CPU, DEFAULT_THRESHOLD_GPU, DEFAULT_POLL_SECS);
}

int main(int argc, char *argv[])
{
    double threshold_cpu = DEFAULT_THRESHOLD_CPU;
    double threshold_gpu = DEFAULT_THRESHOLD_GPU;
    int    poll_secs     = DEFAULT_POLL_SECS;

    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "-tc") == 0 || strcmp(argv[i], "--threshold-cpu") == 0) && i + 1 < argc)
            threshold_cpu = atof(argv[++i]);
        else if ((strcmp(argv[i], "-tg") == 0 || strcmp(argv[i], "--threshold-gpu") == 0) && i + 1 < argc)
            threshold_gpu = atof(argv[++i]);
        else if ((strcmp(argv[i], "-t") == 0 || strcmp(argv[i], "--threshold") == 0) && i + 1 < argc) {
            double v = atof(argv[++i]);
            threshold_cpu = v;
            threshold_gpu = v;
        }
        else if ((strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--poll") == 0) && i + 1 < argc)
            poll_secs = atoi(argv[++i]);
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            usage(argv[0]);
            return 1;
        }
    }

    fprintf(stderr, "[config] cpu_threshold=%.1f%% gpu_threshold=%.1f%% poll=%ds\n",
            threshold_cpu, threshold_gpu, poll_secs);

    signal(SIGINT,  sighandler);
    signal(SIGTERM, sighandler);

    if (systemd_inhibit_init() < 0)
        fprintf(stderr, "[systemd] bus open failed, standby inhibition disabled\n");

    fprintf(stderr, "[main] monitoring started (Ctrl+C to stop)\n");

    while (g_running) {
        double cpu = cpu_read_usage();
        double gpu = -1.0;

        gpu_query_usage(&gpu);

        fprintf(stderr, "[poll] cpu=%.1f%% (threshold %.1f%%)", cpu, threshold_cpu);
        if (gpu >= 0.0)
            fprintf(stderr, " gpu=%.1f%% (threshold %.1f%%)", gpu, threshold_gpu);
        fprintf(stderr, "\n");

        int exceed = 0;
        if (cpu >= 0.0 && cpu >= threshold_cpu)
            exceed = 1;
        if (gpu >= 0.0 && gpu >= threshold_gpu)
            exceed = 1;

        if (exceed)
            do_inhibit();
        else
            do_uninhibit();

        for (int i = 0; i < poll_secs && g_running; i++)
            sleep(1);
    }

    do_uninhibit();
    systemd_inhibit_done();

    fprintf(stderr, "[main] exited\n");
    return 0;
}
