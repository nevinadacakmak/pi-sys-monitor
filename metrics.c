#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "metrics.h"

#define MAXFREQ_PATH "/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq"
#define TEMP_PATH    "/sys/class/thermal/thermal_zone0/temp"
#define MC_NAME      "mc2"   /* matches any container whose name contains this */
#define MC_CMD       "docker ps --filter name=" MC_NAME " --format '{{.Status}}' 2>/dev/null"

/* CPU snapshot from the previous call. Usage is the difference between two
 * snapshots, so we keep the old one here instead of sleeping between reads. */
static double prev_total = 0.0;
static double prev_idle  = 0.0;
static int    have_prev  = 0;

/* Reads the aggregate "cpu" line of /proc/stat. Returns 0 on success. */
static int read_cpu_times(double *total, double *idle)
{
    FILE *f = fopen("/proc/stat", "r");
    if (f == NULL)
        return -1;

    char line[256];
    char *r = fgets(line, sizeof(line), f);
    fclose(f);
    if (r == NULL)
        return -1;

    /* user nice system idle iowait irq softirq steal (guest is already
     * counted inside user, so it is not added again) */
    double v[8] = {0};
    int n = sscanf(line, "cpu %lf %lf %lf %lf %lf %lf %lf %lf",
                   &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);
    if (n < 4)
        return -1;

    *total = v[0] + v[1] + v[2] + v[3] + v[4] + v[5] + v[6] + v[7];
    *idle  = v[3] + v[4];
    return 0;
}

void metrics_init(void)
{
    double total, idle;
    if (read_cpu_times(&total, &idle) == 0) {
        prev_total = total;
        prev_idle  = idle;
        have_prev  = 1;
    }
}

/* CPU usage in percent since the previous snapshot. */
static double cpu_usage(void)
{
    double total, idle;
    if (read_cpu_times(&total, &idle) < 0)
        return 0.0;

    double usage = 0.0;
    if (have_prev) {
        double total_diff = total - prev_total;
        double idle_diff  = idle - prev_idle;
        if (total_diff > 0.0)
            usage = (total_diff - idle_diff) / total_diff * 100.0;
    }

    prev_total = total;
    prev_idle  = idle;
    have_prev  = 1;

    if (usage < 0.0)   usage = 0.0;
    if (usage > 100.0) usage = 100.0;
    return usage;
}

/* First line of a small sysfs/proc file as a number, or fallback on failure. */
static long read_long(const char *path, long fallback)
{
    FILE *f = fopen(path, "r");
    if (f == NULL)
        return fallback;

    char buf[32];
    char *r = fgets(buf, sizeof(buf), f);
    fclose(f);
    if (r == NULL)
        return fallback;

    return strtol(buf, NULL, 10);
}

/* Counts "processor" entries. ARM and x86 both have one per core, unlike the
 * "cpu cores" field which only exists on x86. */
static int count_cores(void)
{
    FILE *f = fopen("/proc/cpuinfo", "r");
    if (f == NULL)
        return 0;

    char line[256];
    int cores = 0;
    int at_line_start = 1;      /* a long line arrives in several chunks */
    while (fgets(line, sizeof(line), f) != NULL) {
        if (at_line_start && strncmp(line, "processor", 9) == 0)
            cores++;
        at_line_start = (strchr(line, '\n') != NULL);
    }
    fclose(f);
    return cores;
}

/* Total and available memory in kB (looked up by name, not by line number). */
static void read_meminfo(double *total_kb, double *avail_kb)
{
    *total_kb = 0.0;
    *avail_kb = 0.0;

    FILE *f = fopen("/proc/meminfo", "r");
    if (f == NULL)
        return;

    char line[128];
    while (fgets(line, sizeof(line), f) != NULL) {
        double v;
        if (sscanf(line, "MemTotal: %lf", &v) == 1)
            *total_kb = v;
        else if (sscanf(line, "MemAvailable: %lf", &v) == 1)
            *avail_kb = v;

        if (*total_kb > 0.0 && *avail_kb > 0.0)
            break;
    }
    fclose(f);
}

static double read_uptime(void)
{
    FILE *f = fopen("/proc/uptime", "r");
    if (f == NULL)
        return 0.0;

    double up = 0.0;
    if (fscanf(f, "%lf", &up) != 1)
        up = 0.0;
    fclose(f);
    return up;
}

/* Only a coarse status leaves this function. The raw docker status string
 * ("Up 4 months (healthy)") is not sent to clients. */
static const char *mc_status(void)
{
    FILE *p = popen(MC_CMD, "r");
    if (p == NULL)
        return "unknown";

    char line[64] = {0};
    char *r = fgets(line, sizeof(line), p);
    pclose(p);

    if (r != NULL && strncmp(line, "Up", 2) == 0)
        return "running";
    return "stopped";
}

int calculate_metrics(char *out, size_t out_size)
{
    double total_kb, avail_kb;
    read_meminfo(&total_kb, &avail_kb);
    double used_kb = (total_kb > 0.0 && avail_kb > 0.0) ? total_kb - avail_kb : 0.0;

    int n = snprintf(out, out_size,
        "{\"numOfCores\":%d,\"memoUtil\":%.0f,\"overallValue\":%.0f,"
        "\"maxFreq\":%ld,\"cpuValue\":%.2f,\"temperature\":%.2f,"
        "\"upTime\":%.2f,\"McServer\":\"%s\"}",
        count_cores(), used_kb, total_kb,
        read_long(MAXFREQ_PATH, 0), cpu_usage(), read_long(TEMP_PATH, 0) / 1000.0,
        read_uptime(), mc_status());

    /* snprintf returns the length it WANTED to write; >= out_size means cut off */
    if (n < 0 || (size_t)n >= out_size)
        return -1;
    return 0;
}