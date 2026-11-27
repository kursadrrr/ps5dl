#include "ps5dl.h"

#include <curl/curl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef PS5_BUILD
#include <sys/syscall.h>
#endif

volatile int g_keep_running = 1;
volatile int g_rebind_http = 0;
volatile int g_net_online = 1;
volatile int g_net_epoch = 0;
char g_data_dir[MAX_PATH_LEN] = PS5DL_DATA_DIR;
char g_default_dest[MAX_PATH_LEN] = PS5DL_DEFAULT_DEST;
int  g_listen_port = PS5DL_PORT;

#ifdef PS5_BUILD
static volatile int g_sigcont_seen = 0;
static void handle_sigcont(int sig) {
    (void)sig;
    g_sigcont_seen = 1;
    g_rebind_http = 1;
}
#else
static void handle_sigint(int sig) {
    (void)sig;
    g_keep_running = 0;
}
#endif

static void *net_watchdog_thread(void *arg) {
    (void)arg;
    char last_ip[64];
    ps5dl_get_local_ip(last_ip, sizeof(last_ip));
    g_net_online = (strcmp(last_ip, "127.0.0.1") != 0) ? 1 : 0;

    while (g_keep_running) {
        for (int i = 0; i < 10 && g_keep_running; i++) usleep(200000);
        if (!g_keep_running) break;

        char cur_ip[64];
        ps5dl_get_local_ip(cur_ip, sizeof(cur_ip));
        int now_online = (strcmp(cur_ip, "127.0.0.1") != 0) ? 1 : 0;

        int sigcont = 0;
#ifdef PS5_BUILD
        if (g_sigcont_seen) { g_sigcont_seen = 0; sigcont = 1; }
#endif

        if (!now_online && g_net_online) {
            g_net_online = 0;
            ps5dl_log("[NET] Ağ bağlantısı koptu; yeni ağ bekleniyor...");
        } else if (now_online && (!g_net_online || strcmp(cur_ip, last_ip) != 0 || sigcont)) {
            int ip_changed = (strcmp(cur_ip, last_ip) != 0);
            int recovered = (!g_net_online);
            ps5dl_log("[NET] Ağ yenilendi (%s -> %s%s); DNS ve port yenileniyor...",
                      last_ip, cur_ip, sigcont ? ", uyku dönüşü" : "");
            snprintf(last_ip, sizeof(last_ip), "%s", cur_ip);
            g_net_online = 1;

            /* Wait briefly for router/DHCP/DNS to settle on new link */
            sleep(2);
            ps5dl_refresh_dns();
            g_net_epoch++;
            g_rebind_http = 1;
            dl_on_network_recovered();

            if (ip_changed) {
                ps5dl_notify("PS5DL: Yeni ağ -> http://%s:%d", cur_ip, g_listen_port);
            } else if (recovered || sigcont) {
                ps5dl_notify("PS5DL: Ağ geri geldi -> http://%s:%d", cur_ip, g_listen_port);
            }
        }
    }
    return NULL;
}

static void kill_previous_instance(void) {
    char pid_path[MAX_PATH_LEN];
    snprintf(pid_path, sizeof(pid_path), "%s/ps5dl.pid", g_data_dir);
    FILE *fp = fopen(pid_path, "r");
    if (fp) {
        int old_pid = 0;
        if (fscanf(fp, "%d", &old_pid) == 1 && old_pid > 1 && old_pid != (int)getpid()) {
            if (kill((pid_t)old_pid, SIGKILL) == 0) {
                usleep(500000);
            }
        }
        fclose(fp);
    }
    ensure_dir_recursive(g_data_dir);
    fp = fopen(pid_path, "w");
    if (fp) {
        fprintf(fp, "%d\n", (int)getpid());
        fclose(fp);
    }
}

int main(int argc, char *argv[]) {
    umask(0);

#ifdef PS5_BUILD
    syscall(SYS_thr_set_name, -1, "ps5dl.elf");
    signal(SIGPIPE, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    signal(SIGALRM, SIG_IGN);
    signal(SIGCONT, handle_sigcont);
#else
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, handle_sigint);
    signal(SIGTERM, handle_sigint);
    if (argc >= 2) snprintf(g_data_dir, sizeof(g_data_dir), "%s", argv[1]);
    if (argc >= 3) snprintf(g_default_dest, sizeof(g_default_dest), "%s", argv[2]);
    if (argc >= 4) g_listen_port = atoi(argv[3]);
#endif
    (void)argc; (void)argv;

    kill_previous_instance();
    ps5dl_log("=== PS5DL v%s başlatılıyor (port %d) ===", PS5DL_VERSION, g_listen_port);

    if (curl_global_init(CURL_GLOBAL_ALL) != 0) {
        ps5dl_log("[FATAL] curl_global_init başarısız");
        return 1;
    }

    pkg_installer_init();
    dl_init();

    pthread_t wd_tid;
    int wd_ok = 0;
    pthread_attr_t wd_attr;
    pthread_attr_init(&wd_attr);
    pthread_attr_setstacksize(&wd_attr, 256 * 1024);
    if (pthread_create(&wd_tid, &wd_attr, net_watchdog_thread, NULL) == 0) {
        wd_ok = 1;
    }
    pthread_attr_destroy(&wd_attr);

    http_server_run(g_listen_port);
    if (wd_ok) pthread_join(wd_tid, NULL);
    dl_shutdown();
    curl_global_cleanup();

    ps5dl_log("=== PS5DL temiz kapatıldı ===");
    return 0;
}
