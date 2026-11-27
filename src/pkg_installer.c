#include "ps5dl.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef PS5_BUILD
#include <dlfcn.h>

/* Sony reads past the 6 pointers on FW 13.60 (offset 0x30): non-zero stack
 * leftovers there trigger DbgCancelPatch and fail immediately with 0x80B2116F. */
typedef struct {
    const char *uri;
    const char *ex_uri;
    const char *playgo_scenario_id;
    const char *content_id;
    const char *content_name;
    const char *icon_url;
    uint64_t    unknown_30;
    uint64_t    reserved[7];
} pkg_metadata_t;
_Static_assert(sizeof(pkg_metadata_t) == 0x70, "pkg_metadata_t must be 0x70 bytes");

typedef struct {
    char content_id[48];
    int type;
    int platform;
} pkg_info_t;

typedef struct {
    int32_t error_code;
    int32_t version;
    char description[512];
    char type[9];
} SceAppInstallErrorInfo;

typedef struct {
    char status[16];
    char src_type[8];
    uint32_t remain_time;
    uint64_t downloaded_size;
    uint64_t initial_chunk_size;
    uint64_t total_size;
    uint32_t promote_progress;
    SceAppInstallErrorInfo error_info;
    int32_t local_copy_percent;
    bool is_copy_only;
} SceAppInstallStatusInstalled;

typedef struct {
    char languages[30][8];
    char playgo_scenario_ids[64][3];
    char content_ids[64][48];
    unsigned char unknown[6480];
} playgo_info_t;

typedef int (*fn_appinst_init_t)(void);
typedef int (*fn_appinst_install_t)(const pkg_metadata_t *, pkg_info_t *, playgo_info_t *);
typedef int (*fn_appinst_status_t)(const char *, SceAppInstallStatusInstalled *);

static fn_appinst_init_t    p_sceAppInstUtilInitialize = NULL;
static fn_appinst_install_t p_sceAppInstUtilInstallByPackage = NULL;
static fn_appinst_status_t  p_sceAppInstUtilGetInstallStatus = NULL;
static int g_appinst_loaded = 0;

static int load_appinst_symbols(char *err_out, size_t err_len) {
    if (g_appinst_loaded) return 0;
    /* Load dependencies first in case elfldr environment didn't preload them */
    dlopen("libSceIpmi.sprx", RTLD_LAZY);
    dlopen("libSceUserService.sprx", RTLD_LAZY);
    dlopen("libSceSystemService.sprx", RTLD_LAZY);
    void *h = dlopen("libSceAppInstUtil.sprx", RTLD_LAZY);
    if (!h) {
        const char *de = dlerror();
        snprintf(err_out, err_len, "libSceAppInstUtil.sprx yüklenemedi: %s", de ? de : "bilinmeyen");
        return -1;
    }
    p_sceAppInstUtilInitialize       = (fn_appinst_init_t)dlsym(h, "sceAppInstUtilInitialize");
    p_sceAppInstUtilInstallByPackage = (fn_appinst_install_t)dlsym(h, "sceAppInstUtilInstallByPackage");
    p_sceAppInstUtilGetInstallStatus = (fn_appinst_status_t)dlsym(h, "sceAppInstUtilGetInstallStatus");
    if (!p_sceAppInstUtilInitialize || !p_sceAppInstUtilInstallByPackage || !p_sceAppInstUtilGetInstallStatus) {
        snprintf(err_out, err_len, "SceAppInstUtil sembolleri çözümlenemedi");
        return -1;
    }
    g_appinst_loaded = 1;
    return 0;
}
#endif

static pthread_mutex_t g_pkg_mtx = PTHREAD_MUTEX_INITIALIZER;
static PkgInstallState g_pkg;
static unsigned int g_stream_seq = 0;
#ifdef PS5_BUILD
static int g_appinst_inited = 0;
#endif

void pkg_installer_init(void) {
    pthread_mutex_lock(&g_pkg_mtx);
    memset(&g_pkg, 0, sizeof(g_pkg));
    snprintf(g_pkg.state, sizeof(g_pkg.state), "idle");
    pthread_mutex_unlock(&g_pkg_mtx);
}

static int has_pkg_ext(const char *path) {
    size_t len = strlen(path);
    return (len > 4 && strcasecmp(path + len - 4, ".pkg") == 0);
}

static uint64_t read_le64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= ((uint64_t)p[i]) << (i * 8);
    return v;
}

static int read_pkg_header_info(const char *path, char *cid_out, size_t cid_len,
                                int64_t *size_out, char *err_out, size_t err_len) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        snprintf(err_out, err_len, "PKG dosyası bulunamadı veya okunamıyor");
        return -1;
    }
    if (st.st_size < 0x100) {
        snprintf(err_out, err_len, "Dosya çok küçük (geçerli PKG değil)");
        return -1;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        snprintf(err_out, err_len, "Dosya açılamadı (errno %d)", errno);
        return -1;
    }
    uint8_t hdr[0x80];
    ssize_t n = pread(fd, hdr, sizeof(hdr), 0);
    if (n < 0x64) {
        close(fd);
        snprintf(err_out, err_len, "PKG başlığı okunamadı");
        return -1;
    }

    uint64_t fsize = (uint64_t)st.st_size;
    uint64_t cnt_offset = 0;
    int valid_pkg = 0;
    int has_cnt = 0;

    /* Accept PS4 (\x7FCNT) and PS5 (\x7FFIH / \x7FLIH) Sony package headers */
    if (memcmp(hdr, "\x7F" "CNT", 4) == 0) {
        valid_pkg = 1;
        has_cnt = 1;
        cnt_offset = 0;
    } else if (memcmp(hdr, "\x7F" "FIH", 4) == 0) {
        valid_pkg = 1;
        uint64_t cand = read_le64(hdr + 0x58);
        if (cand > 0 && cand + 0x80 <= fsize) {
            uint8_t chdr[0x80];
            if (pread(fd, chdr, sizeof(chdr), (off_t)cand) == (ssize_t)sizeof(chdr) &&
                memcmp(chdr, "\x7F" "CNT", 4) == 0) {
                memcpy(hdr, chdr, sizeof(hdr));
                cnt_offset = cand;
                has_cnt = 1;
            }
        }
    } else if (memcmp(hdr, "\x7F" "LIH", 4) == 0) {
        valid_pkg = 1;
        uint64_t cand = read_le64(hdr + 0x30);
        if (cand >= 0x80 && cand + 0x80 <= fsize) {
            uint8_t chdr[0x80];
            if (pread(fd, chdr, sizeof(chdr), (off_t)cand) == (ssize_t)sizeof(chdr) &&
                memcmp(chdr, "\x7F" "CNT", 4) == 0) {
                memcpy(hdr, chdr, sizeof(hdr));
                cnt_offset = cand;
                has_cnt = 1;
            }
        }
    }
    close(fd);
    (void)cnt_offset;

    if (!valid_pkg) {
        snprintf(err_out, err_len,
                 "Geçersiz PKG imzası (beklenen CNT/FIH/LIH, okunan: %02X %02X %02X %02X)",
                 hdr[0], hdr[1], hdr[2], hdr[3]);
        return -1;
    }
    if (cid_out && cid_len > 0) {
        cid_out[0] = '\0';
        if (has_cnt) {
            size_t i = 0;
            while (i < 36 && i + 1 < cid_len && hdr[0x40 + i] >= 0x20 && hdr[0x40 + i] < 0x7F) {
                cid_out[i] = (char)hdr[0x40 + i];
                i++;
            }
            cid_out[i] = '\0';
        }
    }
    if (size_out) *size_out = (int64_t)st.st_size;
    return 0;
}

static const char *basename_ptr(const char *path) {
    const char *s = strrchr(path, '/');
    return s ? (s + 1) : path;
}

int pkg_stream_lookup(const char *token, char *path_out, size_t path_len, int64_t *size_out) {
    int ok = 0;
    pthread_mutex_lock(&g_pkg_mtx);
    if (g_pkg.stream_token[0] && strcmp(g_pkg.stream_token, token) == 0 && g_pkg.path[0]) {
        snprintf(path_out, path_len, "%s", g_pkg.path);
        if (size_out) *size_out = g_pkg.total_bytes;
        ok = 1;
    }
    pthread_mutex_unlock(&g_pkg_mtx);
    return ok ? 0 : -1;
}

#ifdef PS5_BUILD
static const char *pkg_error_hint(uint32_t code) {
    switch (code) {
        case 0x80A30002u:
        case 0x80B21104u: return "Yeterli boş disk alanı yok";
        case 0x80A30004u:
        case 0x80A3000Au: return "Önce ana oyunu (base) kurmalısın";
        case 0x80A30008u:
        case 0x80A30009u: return "Paket bozuk veya desteklenmeyen içerik türü";
        case 0x80A3000Cu: return "Kurmadan önce ilgili oyunu kapat";
        case 0x80A3000Du: return "PS5 sistem sürümü bu paket için eski";
        case 0x80A3000Fu: return "Bu yama farklı bir oyun için";
        case 0x80A30011u: return "Ana oyun sürümü bu yama ile uyuşmuyor";
        case 0x80A30017u: return "Bu DLC için önce ana oyun kurulmalı";
        case 0x80A30019u: return "Yama (patch) paketi geçersiz veya bozuk";
        case 0x80B21121u: return "PS5 ağ bağlantısı yok";
        case 0x80B2116Fu: return "Sistem yükleyici slot reddetti (PLAYGO_INVALID_SLOT)";
        default:          return NULL;
    }
}
#endif

static void *pkg_install_worker(void *arg) {
    (void)arg;

    char pkg_path[MAX_PATH_LEN];
    char pkg_name[MAX_NAME_LEN];
    char stream_token[128];
    int64_t file_size = 0;

    pthread_mutex_lock(&g_pkg_mtx);
    snprintf(pkg_path, sizeof(pkg_path), "%s", g_pkg.path);
    snprintf(pkg_name, sizeof(pkg_name), "%s", g_pkg.filename);
    snprintf(stream_token, sizeof(stream_token), "%s", g_pkg.stream_token);
    file_size = g_pkg.total_bytes;
    pthread_mutex_unlock(&g_pkg_mtx);

    /* Display name without .pkg suffix */
    char disp_name[MAX_NAME_LEN];
    snprintf(disp_name, sizeof(disp_name), "%s", pkg_name);
    size_t dlen = strlen(disp_name);
    if (dlen > 4 && strcasecmp(disp_name + dlen - 4, ".pkg") == 0) disp_name[dlen - 4] = '\0';

    char uri[1024];
    snprintf(uri, sizeof(uri), "http://127.0.0.1:%d/pkgstream/%s", g_listen_port, stream_token);

    ps5dl_log("[PKG] Kurulum başlatılıyor: %s -> %s", pkg_path, uri);
    ps5dl_notify("PS5DL: PKG kuruluyor: %s", disp_name);

#ifdef PS5_BUILD
    char dl_err[MAX_ERR_LEN] = {0};
    if (load_appinst_symbols(dl_err, sizeof(dl_err)) != 0) {
        pthread_mutex_lock(&g_pkg_mtx);
        g_pkg.active = 0;
        snprintf(g_pkg.state, sizeof(g_pkg.state), "failed");
        snprintf(g_pkg.error, sizeof(g_pkg.error), "%s", dl_err);
        pthread_mutex_unlock(&g_pkg_mtx);
        ps5dl_log("[PKG] %s", dl_err);
        return NULL;
    }

    if (!g_appinst_inited) {
        int irc = p_sceAppInstUtilInitialize();
        ps5dl_log("[PKG] sceAppInstUtilInitialize rc=0x%08X", (unsigned)irc);
        if (irc != 0 && (uint32_t)irc != 0x80A30001u) {
            pthread_mutex_lock(&g_pkg_mtx);
            g_pkg.active = 0;
            snprintf(g_pkg.state, sizeof(g_pkg.state), "failed");
            snprintf(g_pkg.error, sizeof(g_pkg.error), "sceAppInstUtilInitialize hatası (0x%08X)", (unsigned)irc);
            g_pkg.error_code = irc;
            pthread_mutex_unlock(&g_pkg_mtx);
            return NULL;
        }
        g_appinst_inited = 1;
    }

    pkg_metadata_t *meta = (pkg_metadata_t *)calloc(1, sizeof(pkg_metadata_t));
    pkg_info_t *info = (pkg_info_t *)calloc(1, sizeof(pkg_info_t));
    playgo_info_t *playgo = (playgo_info_t *)calloc(1, sizeof(playgo_info_t));
    if (!meta || !info || !playgo) {
        free(meta);
        free(info);
        free(playgo);
        pthread_mutex_lock(&g_pkg_mtx);
        g_pkg.active = 0;
        snprintf(g_pkg.state, sizeof(g_pkg.state), "failed");
        snprintf(g_pkg.error, sizeof(g_pkg.error), "Bellek yetersiz");
        pthread_mutex_unlock(&g_pkg_mtx);
        return NULL;
    }

    meta->uri                = uri;
    meta->ex_uri             = "";
    meta->playgo_scenario_id = "";
    meta->content_id         = "";
    meta->content_name       = disp_name;
    meta->icon_url           = "";

    int rc = p_sceAppInstUtilInstallByPackage(meta, info, playgo);
    ps5dl_log("[PKG] sceAppInstUtilInstallByPackage (HTTP) rc=0x%08X cid=%s",
              (unsigned)rc, info->content_id);

    /* Only use direct storage fallback if offline (0x80B21121) AND on USB */
    if ((uint32_t)rc == 0x80B21121u && strncmp(pkg_path, "/mnt/usb", 8) == 0) {
        memset(meta, 0, sizeof(*meta));
        memset(info, 0, sizeof(*info));
        memset(playgo, 0, sizeof(*playgo));
        meta->uri                = pkg_path;
        meta->ex_uri             = "";
        meta->playgo_scenario_id = "";
        meta->content_id         = "";
        meta->content_name       = disp_name;
        meta->icon_url           = "";
        int rc2 = p_sceAppInstUtilInstallByPackage(meta, info, playgo);
        ps5dl_log("[PKG] sceAppInstUtilInstallByPackage (USB direct fallback) rc=0x%08X cid=%s",
                  (unsigned)rc2, info->content_id);
        if (rc2 == 0) rc = 0;
    }

    if (rc != 0) {
        const char *hint = pkg_error_hint((uint32_t)rc);
        pthread_mutex_lock(&g_pkg_mtx);
        g_pkg.active = 0;
        snprintf(g_pkg.state, sizeof(g_pkg.state), "failed");
        g_pkg.error_code = rc;
        if (hint) {
            snprintf(g_pkg.error, sizeof(g_pkg.error), "%s (0x%08X)", hint, (unsigned)rc);
        } else {
            snprintf(g_pkg.error, sizeof(g_pkg.error), "Kurulum başlatılamadı (0x%08X)", (unsigned)rc);
        }
        pthread_mutex_unlock(&g_pkg_mtx);
        ps5dl_notify("PS5DL: PKG kurulum hatası (0x%08X)", (unsigned)rc);
        free(meta);
        free(info);
        free(playgo);
        return NULL;
    }

    info->content_id[sizeof(info->content_id) - 1] = '\0';
    pthread_mutex_lock(&g_pkg_mtx);
    if (info->content_id[0]) {
        snprintf(g_pkg.content_id, sizeof(g_pkg.content_id), "%s", info->content_id);
    }
    snprintf(g_pkg.state, sizeof(g_pkg.state), "installing");
    snprintf(g_pkg.status_text, sizeof(g_pkg.status_text), "PS5 sistem kurulumu sürüyor...");
    pthread_mutex_unlock(&g_pkg_mtx);

    /* Monitor install status while keeping /pkgstream active until done */
    int unknown_streak = 0;
    int seen_progress = 0;
    while (g_keep_running) {
        usleep(600000);
        SceAppInstallStatusInstalled st;
        memset(&st, 0, sizeof(st));
        int sres = p_sceAppInstUtilGetInstallStatus(info->content_id, &st);
        if (sres != 0) {
            unknown_streak++;
            if (unknown_streak >= 15) {
                /* System finished and cleared status entry or handed off to Notifications */
                pthread_mutex_lock(&g_pkg_mtx);
                g_pkg.active = 0;
                if (seen_progress && g_pkg.percent >= 95.0) {
                    snprintf(g_pkg.state, sizeof(g_pkg.state), "completed");
                    g_pkg.percent = 100.0;
                    snprintf(g_pkg.status_text, sizeof(g_pkg.status_text), "Kurulum tamamlandı");
                } else {
                    snprintf(g_pkg.state, sizeof(g_pkg.state), "submitted");
                    snprintf(g_pkg.status_text, sizeof(g_pkg.status_text),
                             "PS5 Bildirimler menüsüne aktarıldı — ilerlemeyi PS5 ekranından takip et");
                }
                pthread_mutex_unlock(&g_pkg_mtx);
                break;
            }
            continue;
        }
        unknown_streak = 0;
        st.status[sizeof(st.status) - 1] = '\0';
        st.error_info.description[sizeof(st.error_info.description) - 1] = '\0';

        double pct = 0.0;
        uint64_t tot = st.total_size ? st.total_size : (uint64_t)file_size;
        if (tot > 0 && st.downloaded_size > 0) {
            pct = (double)st.downloaded_size * 100.0 / (double)tot;
            if (pct > 100.0) pct = 100.0;
            seen_progress = 1;
        } else if (st.local_copy_percent > 0) {
            pct = (double)st.local_copy_percent;
            seen_progress = 1;
        } else if (st.promote_progress > 0) {
            pct = (double)st.promote_progress;
            seen_progress = 1;
        }

        pthread_mutex_lock(&g_pkg_mtx);
        g_pkg.copied_bytes = (int64_t)st.downloaded_size;
        if (st.total_size > 0) g_pkg.total_bytes = (int64_t)st.total_size;
        g_pkg.percent = pct;
        snprintf(g_pkg.status_text, sizeof(g_pkg.status_text), "%s", st.status);

        if (strcasecmp(st.status, "playable") == 0 || strcasecmp(st.status, "installed") == 0) {
            g_pkg.percent = 100.0;
            g_pkg.copied_bytes = g_pkg.total_bytes;
            g_pkg.active = 0;
            snprintf(g_pkg.state, sizeof(g_pkg.state), "completed");
            snprintf(g_pkg.status_text, sizeof(g_pkg.status_text), "Kuruldu ve oynamaya hazır!");
            pthread_mutex_unlock(&g_pkg_mtx);
            ps5dl_notify("PS5DL: Kurulum bitti: %s", disp_name);
            ps5dl_log("[PKG] Kurulum tamamlandı: %s (%s)", disp_name, info->content_id);
            break;
        }
        if (strcasecmp(st.status, "error") == 0 || st.error_info.error_code != 0) {
            g_pkg.active = 0;
            snprintf(g_pkg.state, sizeof(g_pkg.state), "failed");
            g_pkg.error_code = st.error_info.error_code;
            snprintf(g_pkg.error, sizeof(g_pkg.error), "PS5 kurulum hatası (0x%08X)%s%s",
                     (unsigned)st.error_info.error_code,
                     st.error_info.description[0] ? ": " : "",
                     st.error_info.description);
            pthread_mutex_unlock(&g_pkg_mtx);
            ps5dl_notify("PS5DL: Kurulum hatası: %s (0x%08X)", disp_name, (unsigned)st.error_info.error_code);
            ps5dl_log("[PKG] Kurulum hatası: %s (0x%08X) %s", disp_name, (unsigned)st.error_info.error_code, st.error_info.description);
            break;
        }
        if (strcasecmp(st.status, "canceled") == 0 || strcasecmp(st.status, "cancelled") == 0) {
            g_pkg.active = 0;
            snprintf(g_pkg.state, sizeof(g_pkg.state), "failed");
            snprintf(g_pkg.error, sizeof(g_pkg.error), "Kurulum PS5 üzerinden iptal edildi");
            pthread_mutex_unlock(&g_pkg_mtx);
            break;
        }
        pthread_mutex_unlock(&g_pkg_mtx);
    }

    free(meta);
    free(info);
    free(playgo);
#else
    /* Host simulation for macOS automated testing */
    pthread_mutex_lock(&g_pkg_mtx);
    snprintf(g_pkg.state, sizeof(g_pkg.state), "installing");
    snprintf(g_pkg.status_text, sizeof(g_pkg.status_text), "Host simülasyonu");
    g_pkg.percent = 50.0;
    pthread_mutex_unlock(&g_pkg_mtx);
    usleep(300000);
    pthread_mutex_lock(&g_pkg_mtx);
    g_pkg.percent = 100.0;
    g_pkg.copied_bytes = file_size;
    g_pkg.active = 0;
    snprintf(g_pkg.state, sizeof(g_pkg.state), "completed");
    snprintf(g_pkg.status_text, sizeof(g_pkg.status_text), "Host simülasyonu tamamlandı");
    pthread_mutex_unlock(&g_pkg_mtx);
#endif
    return NULL;
}

int pkg_installer_start(const char *path, char *err_out, size_t err_len) {
    if (!path || !path[0] || !is_allowed_file_path(path)) {
        snprintf(err_out, err_len, "İzin verilmeyen dosya yolu");
        return -1;
    }
    if (!has_pkg_ext(path)) {
        snprintf(err_out, err_len, "Sadece .pkg dosyaları kurulabilir");
        return -1;
    }

    char cid[64] = {0};
    int64_t fsize = 0;
    if (read_pkg_header_info(path, cid, sizeof(cid), &fsize, err_out, err_len) != 0) {
        return -1;
    }

    pthread_mutex_lock(&g_pkg_mtx);
    if (g_pkg.active) {
        pthread_mutex_unlock(&g_pkg_mtx);
        snprintf(err_out, err_len, "Zaten devam eden bir PKG kurulumu var");
        return -1;
    }

    memset(&g_pkg, 0, sizeof(g_pkg));
    g_pkg.active = 1;
    snprintf(g_pkg.state, sizeof(g_pkg.state), "starting");
    snprintf(g_pkg.path, sizeof(g_pkg.path), "%s", path);
    snprintf(g_pkg.filename, sizeof(g_pkg.filename), "%s", basename_ptr(path));
    snprintf(g_pkg.content_id, sizeof(g_pkg.content_id), "%s", cid);
    g_pkg.total_bytes = fsize;
    g_pkg.copied_bytes = 0;
    g_pkg.percent = 0.0;
    snprintf(g_pkg.status_text, sizeof(g_pkg.status_text), "Başlatılıyor...");
    snprintf(g_pkg.stream_token, sizeof(g_pkg.stream_token), "pkg-%lu-%u.pkg",
             (unsigned long)time(NULL), ++g_stream_seq);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, THREAD_STACK_SIZE);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t tid;
    int cr = pthread_create(&tid, &attr, pkg_install_worker, NULL);
    pthread_attr_destroy(&attr);
    if (cr != 0) {
        g_pkg.active = 0;
        snprintf(g_pkg.state, sizeof(g_pkg.state), "failed");
        pthread_mutex_unlock(&g_pkg_mtx);
        snprintf(err_out, err_len, "Kurulum thread'i başlatılamadı");
        return -1;
    }
    pthread_mutex_unlock(&g_pkg_mtx);
    return 0;
}

void pkg_installer_clear_status(void) {
    pthread_mutex_lock(&g_pkg_mtx);
    if (!g_pkg.active) {
        snprintf(g_pkg.state, sizeof(g_pkg.state), "idle");
        g_pkg.error[0] = '\0';
        g_pkg.status_text[0] = '\0';
    }
    pthread_mutex_unlock(&g_pkg_mtx);
}

void pkg_installer_append_status_json(char *out, size_t out_len) {
    pthread_mutex_lock(&g_pkg_mtx);
    char fn_e[MAX_NAME_LEN * 2], p_e[MAX_PATH_LEN * 2], cid_e[128], st_e[256], err_e[MAX_ERR_LEN * 2];
    json_escape(g_pkg.filename, fn_e, sizeof(fn_e));
    json_escape(g_pkg.path, p_e, sizeof(p_e));
    json_escape(g_pkg.content_id, cid_e, sizeof(cid_e));
    json_escape(g_pkg.status_text, st_e, sizeof(st_e));
    json_escape(g_pkg.error, err_e, sizeof(err_e));
    snprintf(out, out_len,
             "{\"active\":%s,\"state\":\"%s\",\"filename\":\"%s\",\"path\":\"%s\","
             "\"content_id\":\"%s\",\"percent\":%.1f,\"copied\":%lld,\"total\":%lld,"
             "\"status_text\":\"%s\",\"error\":\"%s\",\"error_code\":%d}",
             g_pkg.active ? "true" : "false",
             g_pkg.state[0] ? g_pkg.state : "idle",
             fn_e, p_e, cid_e, g_pkg.percent,
             (long long)g_pkg.copied_bytes, (long long)g_pkg.total_bytes,
             st_e, err_e, g_pkg.error_code);
    pthread_mutex_unlock(&g_pkg_mtx);
}
