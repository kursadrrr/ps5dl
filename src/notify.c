#include "ps5dl.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#ifdef PS5_BUILD
typedef struct notify_request {
    char useless1[45];
    char message[3075];
} notify_request_t;

int sceKernelSendNotificationRequest(int device, notify_request_t *req, size_t size, int blocking);
int sceNetClearDnsCache(void);
#endif

#define LOG_RING_LINES 120
#define LOG_LINE_LEN   320

static pthread_mutex_t g_log_mtx = PTHREAD_MUTEX_INITIALIZER;
static char g_log_ring[LOG_RING_LINES][LOG_LINE_LEN];
static int  g_log_head = 0;
static int  g_log_count = 0;

int64_t ps5dl_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

void ps5dl_log(const char *fmt, ...) {
    char msg[LOG_LINE_LEN - 32];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);

    char line[LOG_LINE_LEN];
    snprintf(line, sizeof(line), "[%02d:%02d:%02d] %s",
             tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec, msg);

    pthread_mutex_lock(&g_log_mtx);
    strncpy(g_log_ring[g_log_head], line, LOG_LINE_LEN - 1);
    g_log_ring[g_log_head][LOG_LINE_LEN - 1] = '\0';
    g_log_head = (g_log_head + 1) % LOG_RING_LINES;
    if (g_log_count < LOG_RING_LINES) g_log_count++;

    char log_path[MAX_PATH_LEN];
    snprintf(log_path, sizeof(log_path), "%s/ps5dl.log", g_data_dir);
    FILE *fp = fopen(log_path, "a");
    if (fp) {
        fprintf(fp, "%s\n", line);
        fclose(fp);
    }
    pthread_mutex_unlock(&g_log_mtx);

#ifndef PS5_BUILD
    fprintf(stderr, "%s\n", line);
#endif
}

void ps5dl_get_logs_json(char *out, size_t out_len) {
    size_t pos = 0;
    pos += snprintf(out + pos, out_len - pos, "{\"logs\":[");
    pthread_mutex_lock(&g_log_mtx);
    int start = (g_log_head - g_log_count + LOG_RING_LINES) % LOG_RING_LINES;
    for (int i = 0; i < g_log_count; i++) {
        int idx = (start + i) % LOG_RING_LINES;
        char esc[LOG_LINE_LEN * 2];
        json_escape(g_log_ring[idx], esc, sizeof(esc));
        if (pos + strlen(esc) + 16 >= out_len) break;
        pos += snprintf(out + pos, out_len - pos, "%s\"%s\"", i ? "," : "", esc);
    }
    pthread_mutex_unlock(&g_log_mtx);
    snprintf(out + pos, out_len - pos, "]}");
}

void ps5dl_notify(const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    ps5dl_log("[NOTIFY] %s", msg);

#ifdef PS5_BUILD
    notify_request_t req;
    memset(&req, 0, sizeof(req));
    snprintf(req.message, sizeof(req.message), "%s", msg);
    sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
#endif
}

void ps5dl_get_local_ip(char *out, size_t out_len) {
    snprintf(out, out_len, "127.0.0.1");
    struct ifaddrs *ifaddr = NULL;
    if (getifaddrs(&ifaddr) != 0 || !ifaddr) return;

    for (struct ifaddrs *ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        struct sockaddr_in *sa = (struct sockaddr_in *)ifa->ifa_addr;
        char ip[INET_ADDRSTRLEN];
        if (!inet_ntop(AF_INET, &sa->sin_addr, ip, sizeof(ip))) continue;
        if (strncmp(ip, "127.", 4) == 0 || strncmp(ip, "169.254.", 8) == 0) continue;
        snprintf(out, out_len, "%s", ip);
        break;
    }
    freeifaddrs(ifaddr);
}

void ps5dl_refresh_dns(void) {
#ifdef PS5_BUILD
    int rc = sceNetClearDnsCache();
    ps5dl_log("[NET] DNS önbelleği temizlendi (rc=%d)", rc);
#endif
}
