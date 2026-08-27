#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>

#include <vulkan/vulkan.h>
#include <systemd/sd-bus.h>

#define DEFAULT_THRESHOLD    10.0
#define DEFAULT_POLL_SECS    2
#define MAX_GPUS             16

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

/* ── Vulkan VRAM monitoring ─────────────────────────────────────────── */

struct gpu_info {
    VkPhysicalDevice phys;
    char             name[256];
    uint64_t         used;
    uint64_t         budget;
};

static VkInstance g_instance = VK_NULL_HANDLE;

static int vulkan_init(void)
{
    VkApplicationInfo app = {
        .sType              = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName   = "inhibit-standby",
        .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
        .pEngineName        = "none",
        .engineVersion      = VK_MAKE_VERSION(1, 0, 0),
        .apiVersion         = VK_API_VERSION_1_1
    };

    const char *ext = VK_EXT_MEMORY_BUDGET_EXTENSION_NAME;

    VkInstanceCreateInfo ci = {
        .sType                   = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo        = &app,
        .enabledExtensionCount   = 1,
        .ppEnabledExtensionNames = &ext
    };

    return vkCreateInstance(&ci, NULL, &g_instance) == VK_SUCCESS ? 0 : -1;
}

static void vulkan_cleanup(void)
{
    if (g_instance != VK_NULL_HANDLE) {
        vkDestroyInstance(g_instance, NULL);
        g_instance = VK_NULL_HANDLE;
    }
}

static int gpu_query_usage(double *out_pct)
{
    *out_pct = 0.0;
    if (g_instance == VK_NULL_HANDLE) return -1;

    VkPhysicalDevice devices[MAX_GPUS];
    uint32_t count = MAX_GPUS;
    if (vkEnumeratePhysicalDevices(g_instance, &count, devices) != VK_SUCCESS || count == 0)
        return -1;

    struct gpu_info gpus[MAX_GPUS];
    int n_gpus = 0;

    for (uint32_t i = 0; i < count && n_gpus < MAX_GPUS; i++) {
        uint32_t ext_count = 0;
        vkEnumerateDeviceExtensionProperties(devices[i], NULL, &ext_count, NULL);
        if (ext_count == 0) continue;

        VkExtensionProperties *exts = malloc(ext_count * sizeof(*exts));
        if (!exts) continue;
        vkEnumerateDeviceExtensionProperties(devices[i], NULL, &ext_count, exts);

        int has_budget = 0;
        for (uint32_t j = 0; j < ext_count; j++) {
            if (strcmp(exts[j].extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME) == 0) {
                has_budget = 1;
                break;
            }
        }
        free(exts);
        if (!has_budget) continue;

        VkPhysicalDeviceMemoryBudgetPropertiesEXT budget = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT
        };
        VkPhysicalDeviceMemoryProperties2 mem2 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2,
            .pNext = &budget
        };
        vkGetPhysicalDeviceMemoryProperties2(devices[i], &mem2);

        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(devices[i], &props);

        struct gpu_info *g = &gpus[n_gpus];
        g->phys = devices[i];
        snprintf(g->name, sizeof(g->name), "%s", props.deviceName);
        g->used   = 0;
        g->budget = 0;

        for (uint32_t h = 0; h < mem2.memoryProperties.memoryHeapCount; h++) {
            if (budget.heapBudget[h] > 0) {
                g->used   += budget.heapUsage[h];
                g->budget += budget.heapBudget[h];
            }
        }
        n_gpus++;
    }

    if (n_gpus == 0) return -1;

    double max_pct = 0.0;
    for (int i = 0; i < n_gpus; i++) {
        if (gpus[i].budget == 0) continue;
        double pct = 100.0 * (double)gpus[i].used / (double)gpus[i].budget;
        fprintf(stderr, "[gpu] %s: %.1f%% VRAM used (%lu / %lu MiB)\n",
                gpus[i].name, pct,
                (unsigned long)(gpus[i].used / (1024 * 1024)),
                (unsigned long)(gpus[i].budget / (1024 * 1024)));
        if (pct > max_pct)
            max_pct = pct;
    }

    *out_pct = max_pct;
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
        "  -t, --threshold PERCENT   CPU/GPU threshold (default: %.0f)\n"
        "  -p, --poll SECONDS        poll interval (default: %d)\n"
        "  -h, --help                show this help\n",
        prog, DEFAULT_THRESHOLD, DEFAULT_POLL_SECS);
}

int main(int argc, char *argv[])
{
    double threshold = DEFAULT_THRESHOLD;
    int    poll_secs = DEFAULT_POLL_SECS;

    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "-t") == 0 || strcmp(argv[i], "--threshold") == 0) && i + 1 < argc)
            threshold = atof(argv[++i]);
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

    fprintf(stderr, "[config] threshold=%.1f%% poll=%ds\n", threshold, poll_secs);

    signal(SIGINT,  sighandler);
    signal(SIGTERM, sighandler);

    if (vulkan_init() < 0)
        fprintf(stderr, "[vulkan] init failed, GPU monitoring disabled\n");

    if (systemd_inhibit_init() < 0)
        fprintf(stderr, "[systemd] bus open failed, standby inhibition disabled\n");

    fprintf(stderr, "[main] monitoring started (Ctrl+C to stop)\n");

    while (g_running) {
        double cpu = cpu_read_usage();
        double gpu = -1.0;

        if (g_instance != VK_NULL_HANDLE)
            gpu_query_usage(&gpu);

        fprintf(stderr, "[poll] cpu=%.1f%%", cpu);
        if (gpu >= 0.0)
            fprintf(stderr, " gpu=%.1f%%", gpu);
        fprintf(stderr, " threshold=%.1f%%\n", threshold);

        int exceed = 0;
        if (cpu >= 0.0 && cpu >= threshold)
            exceed = 1;
        if (gpu >= 0.0 && gpu >= threshold)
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
    vulkan_cleanup();

    fprintf(stderr, "[main] exited\n");
    return 0;
}
