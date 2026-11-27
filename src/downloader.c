#include "ps5dl.h"

#include <ctype.h>
#include <curl/curl.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#ifdef PS5_BUILD
#include "assets_cacert_pem.h"
#endif

static pthread_mutex_t g_jobs_mtx = PTHREAD_MUTEX_INITIALIZER;
static DownloadJob g_jobs[MAX_JOBS];
static int g_job_used[MAX_JOBS];
static int g_next_job_id = 1;
static pthread_t g_sched_thread;
static int g_sched_started = 0;

static void save_state_locked(void);
static void load_state(void);

const char *dl_state_name(JobState st) {
    switch (st) {
        case JOB_QUEUED:      return "queued";
        case JOB_PROBING:     return "probing";
        case JOB_DOWNLOADING: return "downloading";
        case JOB_PAUSED:      return "paused";
        case JOB_COMPLETED:   return "completed";
        case JOB_FAILED:      return "failed";
        case JOB_CANCELLED:   return "cancelled";
        default:              return "unknown";
    }
}

static DownloadJob *find_job_locked(int id) {
    for (int i = 0; i < MAX_JOBS; i++) {
        if (g_job_used[i] && g_jobs[i].id == id) return &g_jobs[i];
    }
    return NULL;
}

static void build_paths(const DownloadJob *job, char *final_path, size_t flen,
                        char *part_path, size_t plen) {
    if (final_path && flen)
        snprintf(final_path, flen, "%s/%s", job->dest_dir, job->filename);
    if (part_path && plen)
        snprintf(part_path, plen, "%s/%s.part", job->dest_dir, job->filename);
}

static void apply_common_curl_opts(CURL *curl, const DownloadJob *job,
                                   struct curl_slist **hdr_list) {
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 15L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 35L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPIDLE, 30L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPINTVL, 15L);
    curl_easy_setopt(curl, CURLOPT_DNS_CACHE_TIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, (long)(128 * 1024));
    curl_easy_setopt(curl, CURLOPT_COOKIEFILE, "");

    int has_ua = 0;
    if (job->headers[0]) {
        char copy[MAX_HEADERS_LEN];
        snprintf(copy, sizeof(copy), "%s", job->headers);
        char *saveptr = NULL;
        for (char *line = strtok_r(copy, "\r\n", &saveptr); line;
             line = strtok_r(NULL, "\r\n", &saveptr)) {
            while (*line == ' ' || *line == '\t') line++;
            if (!*line || !strchr(line, ':')) continue;
            if (strncasecmp(line, "User-Agent:", 11) == 0) has_ua = 1;
            *hdr_list = curl_slist_append(*hdr_list, line);
        }
    }
    if (!has_ua) {
        curl_easy_setopt(curl, CURLOPT_USERAGENT,
            "Mozilla/5.0 (PlayStation 5) AppleWebKit/605.1.15 (KHTML, like Gecko) PS5DL/1.0");
    }
    if (*hdr_list) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, *hdr_list);
    }

    if (job->skip_ssl) {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    } else {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
#ifdef PS5_BUILD
        struct curl_blob blob;
        blob.data = (void *)assets_cacert_pem;
        blob.len = assets_cacert_pem_len;
        blob.flags = CURL_BLOB_COPY;
        curl_easy_setopt(curl, CURLOPT_CAINFO_BLOB, &blob);
#endif
    }
}

/* ==================== Probe Logic ==================== */
typedef struct {
    int64_t content_length;
    int64_t range_total;
    int     accept_ranges;
    char    cd_filename[MAX_NAME_LEN];
} ProbeInfo;

static void parse_content_disposition(const char *val, char *out, size_t out_len) {
    /* Try RFC 5987 filename*=UTF-8''... first */
    const char *p = strcasestr(val, "filename*=");
    if (p) {
        p += 10;
        while (*p == ' ' || *p == '"') p++;
        const char *q = strstr(p, "''");
        if (q) p = q + 2;
        char raw[MAX_NAME_LEN];
        size_t i = 0;
        while (*p && *p != ';' && *p != '"' && *p != '\r' && *p != '\n' && i + 1 < sizeof(raw)) {
            raw[i++] = *p++;
        }
        raw[i] = '\0';
        char dec[MAX_NAME_LEN];
        url_decode(raw, dec, sizeof(dec));
        if (dec[0]) {
            sanitize_filename(dec, out, out_len);
            return;
        }
    }
    /* Try standard filename="..." or filename=... */
    p = strcasestr(val, "filename=");
    if (p) {
        p += 9;
        while (*p == ' ') p++;
        char raw[MAX_NAME_LEN];
        size_t i = 0;
        if (*p == '"') {
            p++;
            while (*p && *p != '"' && *p != '\r' && *p != '\n' && i + 1 < sizeof(raw)) {
                raw[i++] = *p++;
            }
        } else {
            while (*p && *p != ';' && *p != '\r' && *p != '\n' && i + 1 < sizeof(raw)) {
                raw[i++] = *p++;
            }
        }
        raw[i] = '\0';
        if (raw[0]) {
            sanitize_filename(raw, out, out_len);
        }
    }
}

static size_t probe_header_cb(char *buffer, size_t size, size_t nitems, void *userdata) {
    size_t total = size * nitems;
    ProbeInfo *pi = (ProbeInfo *)userdata;
    char line[1024];
    size_t copy = total < sizeof(line) - 1 ? total : sizeof(line) - 1;
    memcpy(line, buffer, copy);
    line[copy] = '\0';
    while (copy > 0 && (line[copy - 1] == '\r' || line[copy - 1] == '\n')) line[--copy] = '\0';

    if (strncasecmp(line, "HTTP/", 5) == 0) {
        /* Reset per redirect hop */
        pi->content_length = -1;
        pi->range_total = -1;
        pi->accept_ranges = 0;
        pi->cd_filename[0] = '\0';
    } else if (strncasecmp(line, "Accept-Ranges:", 14) == 0) {
        if (strcasestr(line + 14, "bytes")) pi->accept_ranges = 1;
    } else if (strncasecmp(line, "Content-Range:", 14) == 0) {
        const char *slash = strchr(line + 14, '/');
        if (slash && slash[1] != '*') {
            int64_t v = strtoll(slash + 1, NULL, 10);
            if (v > 0) {
                pi->range_total = v;
                pi->accept_ranges = 1;
            }
        }
    } else if (strncasecmp(line, "Content-Length:", 15) == 0) {
        int64_t v = strtoll(line + 15, NULL, 10);
        if (v >= 0) pi->content_length = v;
    } else if (strncasecmp(line, "Content-Disposition:", 20) == 0) {
        parse_content_disposition(line + 20, pi->cd_filename, sizeof(pi->cd_filename));
    }
    return total;
}

static size_t probe_discard_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    (void)ptr; (void)userdata;
    /* Stop immediately if server ignored Range and sent 200 full body */
    return 0;
}

static void extract_filename_from_url(const char *url, char *out, size_t out_len) {
    const char *p = strstr(url, "://");
    p = p ? p + 3 : url;
    const char *path = strchr(p, '/');
    if (!path) {
        snprintf(out, out_len, "download_%ld.bin", (long)time(NULL));
        return;
    }
    const char *end = strpbrk(path, "?#");
    size_t plen = end ? (size_t)(end - path) : strlen(path);
    while (plen > 0 && path[plen - 1] == '/') plen--;
    const char *slash = path + plen;
    while (slash > path && *(slash - 1) != '/') slash--;
    size_t blen = (size_t)((path + plen) - slash);
    if (blen == 0) {
        snprintf(out, out_len, "download_%ld.bin", (long)time(NULL));
        return;
    }
    char raw[MAX_NAME_LEN];
    if (blen >= sizeof(raw)) blen = sizeof(raw) - 1;
    memcpy(raw, slash, blen);
    raw[blen] = '\0';
    char dec[MAX_NAME_LEN];
    url_decode(raw, dec, sizeof(dec));
    sanitize_filename(dec, out, out_len);
}

static int probe_url(DownloadJob *job, char *err_out, size_t err_len) {
    ProbeInfo pi;
    memset(&pi, 0, sizeof(pi));
    pi.content_length = -1;
    pi.range_total = -1;

    long http_code = 0;
    char eff_url[MAX_URL_LEN];
    snprintf(eff_url, sizeof(eff_url), "%s", job->url);

    /* Attempt 1: GET with Range: bytes=0-0 (works on almost all CDNs and proves Range support in 1 round-trip!) */
    CURL *curl = curl_easy_init();
    if (!curl) {
        snprintf(err_out, err_len, "curl_easy_init failed");
        return -1;
    }
    struct curl_slist *hdrs = NULL;
    apply_common_curl_opts(curl, job, &hdrs);
    curl_easy_setopt(curl, CURLOPT_URL, job->url);
    curl_easy_setopt(curl, CURLOPT_RANGE, "0-0");
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, probe_header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &pi);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, probe_discard_cb);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 25L);

    CURLcode res = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    char *eurl = NULL;
    if (curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &eurl) == CURLE_OK && eurl && eurl[0]) {
        snprintf(eff_url, sizeof(eff_url), "%s", eurl);
    }
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);

    /* Note: CURLE_WRITE_ERROR is expected because probe_discard_cb returns 0 after headers! */
    int range_ok = (res == CURLE_OK || res == CURLE_WRITE_ERROR) && (http_code == 206 || http_code == 200);

    if (!range_ok && http_code != 401 && http_code != 403 && http_code != 404) {
        /* Attempt 2: plain HEAD fallback */
        memset(&pi, 0, sizeof(pi));
        pi.content_length = -1;
        pi.range_total = -1;
        curl = curl_easy_init();
        if (curl) {
            hdrs = NULL;
            apply_common_curl_opts(curl, job, &hdrs);
            curl_easy_setopt(curl, CURLOPT_URL, job->url);
            curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
            curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, probe_header_cb);
            curl_easy_setopt(curl, CURLOPT_HEADERDATA, &pi);
            curl_easy_setopt(curl, CURLOPT_TIMEOUT, 25L);
            res = curl_easy_perform(curl);
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
            eurl = NULL;
            if (curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &eurl) == CURLE_OK && eurl && eurl[0]) {
                snprintf(eff_url, sizeof(eff_url), "%s", eurl);
            }
            curl_slist_free_all(hdrs);
            curl_easy_cleanup(curl);
        }
    }

    if (res != CURLE_OK && res != CURLE_WRITE_ERROR) {
        snprintf(err_out, err_len, "Bağlantı hatası: %s", curl_easy_strerror(res));
        return -1;
    }
    if (http_code >= 400 || http_code == 0) {
        snprintf(err_out, err_len, "HTTP %ld hatası", http_code);
        return -1;
    }

    pthread_mutex_lock(&g_jobs_mtx);
    snprintf(job->effective_url, sizeof(job->effective_url), "%s", eff_url);
    if (http_code == 206 && pi.range_total > 0) {
        job->total_size = pi.range_total;
        job->accept_ranges = 1;
    } else if (pi.content_length > 0) {
        job->total_size = pi.content_length;
        job->accept_ranges = (http_code == 206) ? 1 : pi.accept_ranges;
    } else {
        job->total_size = -1;
        job->accept_ranges = 0;
    }

    if (job->filename[0] == '\0') {
        if (job->custom_filename[0]) {
            sanitize_filename(job->custom_filename, job->filename, sizeof(job->filename));
        } else if (pi.cd_filename[0]) {
            snprintf(job->filename, sizeof(job->filename), "%s", pi.cd_filename);
        } else {
            extract_filename_from_url(eff_url, job->filename, sizeof(job->filename));
        }
    }
    pthread_mutex_unlock(&g_jobs_mtx);
    return 0;
}

/* ==================== Worker Thread ==================== */
typedef struct {
    DownloadJob *job;
    int          chunk_idx;
    uint8_t     *buf;
    size_t       buf_used;
    int64_t      write_offset;
    int          io_err;
    int          aborted;
} WorkerCtx;

static int pwrite_all(int fd, const uint8_t *data, size_t len, int64_t offset) {
    size_t done = 0;
    while (done < len) {
        ssize_t w = pwrite(fd, data + done, len - done, (off_t)(offset + (int64_t)done));
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (w == 0) return -1;
        done += (size_t)w;
    }
    return 0;
}

static int flush_worker_buf(WorkerCtx *wc) {
    if (wc->buf_used == 0) return 0;
    if (pwrite_all(wc->job->fd, wc->buf, wc->buf_used, wc->write_offset) != 0) {
        wc->io_err = errno ? errno : EIO;
        return -1;
    }
    size_t flushed = wc->buf_used;
    wc->write_offset += (int64_t)flushed;
    wc->buf_used = 0;

    pthread_mutex_lock(&g_jobs_mtx);
    wc->job->chunks[wc->chunk_idx].current = wc->write_offset;
    wc->job->downloaded += (int64_t)flushed;
    pthread_mutex_unlock(&g_jobs_mtx);
    return 0;
}

static size_t worker_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    WorkerCtx *wc = (WorkerCtx *)userdata;
    DownloadJob *job = wc->job;
    size_t nbytes = size * nmemb;

    if (job->pause_requested || job->cancel_requested || !g_keep_running) {
        wc->aborted = 1;
        return 0;
    }

    /* Clamp to chunk end if bounded */
    int64_t end = job->chunks[wc->chunk_idx].end;
    if (end >= 0) {
        int64_t remaining = (end + 1) - (wc->write_offset + (int64_t)wc->buf_used);
        if (remaining <= 0) return nbytes;
        if ((int64_t)nbytes > remaining) nbytes = (size_t)remaining;
    }

    size_t off = 0;
    while (off < nbytes) {
        size_t space = WORKER_BUF_SIZE - wc->buf_used;
        size_t take = (nbytes - off) < space ? (nbytes - off) : space;
        memcpy(wc->buf + wc->buf_used, ptr + off, take);
        wc->buf_used += take;
        off += take;
        if (wc->buf_used >= WORKER_BUF_SIZE) {
            if (flush_worker_buf(wc) != 0) return 0;
        }
    }
    return size * nmemb;
}

static int worker_xfer_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
                          curl_off_t ultotal, curl_off_t ulnow) {
    (void)dltotal; (void)dlnow; (void)ultotal; (void)ulnow;
    WorkerCtx *wc = (WorkerCtx *)clientp;
    if (wc->job->pause_requested || wc->job->cancel_requested || !g_keep_running) {
        wc->aborted = 1;
        return 1;
    }
    return 0;
}

static int is_transient_net_curl_err(CURLcode res) {
    return res == CURLE_COULDNT_RESOLVE_HOST ||
           res == CURLE_COULDNT_RESOLVE_PROXY ||
           res == CURLE_COULDNT_CONNECT ||
           res == CURLE_OPERATION_TIMEDOUT ||
           res == CURLE_RECV_ERROR ||
           res == CURLE_SEND_ERROR ||
           res == CURLE_GOT_NOTHING ||
           res == CURLE_PARTIAL_FILE ||
           res == CURLE_SSL_CONNECT_ERROR;
}

static void *chunk_worker_thread(void *arg) {
    WorkerCtx *wc = (WorkerCtx *)arg;
    DownloadJob *job = wc->job;
    int idx = wc->chunk_idx;

    wc->buf = (uint8_t *)malloc(WORKER_BUF_SIZE);
    if (!wc->buf) {
        wc->io_err = ENOMEM;
        free(wc);
        return NULL;
    }

    pthread_mutex_lock(&g_jobs_mtx);
    job->chunks[idx].active = 1;
    job->active_workers++;
    pthread_mutex_unlock(&g_jobs_mtx);

    const int max_retries = 20;
    int use_original_url = 0;

    for (int attempt = 0; attempt <= max_retries; attempt++) {
        if (job->pause_requested || job->cancel_requested || !g_keep_running) break;

        /* If network is currently down, wait until watchdog detects network return */
        if (!g_net_online) {
            for (int w = 0; w < 300 && !g_net_online; w++) {
                if (job->pause_requested || job->cancel_requested || !g_keep_running) break;
                usleep(200000);
            }
            if (job->pause_requested || job->cancel_requested || !g_keep_running) break;
        }

        pthread_mutex_lock(&g_jobs_mtx);
        int64_t cur = job->chunks[idx].current;
        int64_t end = job->chunks[idx].end;
        pthread_mutex_unlock(&g_jobs_mtx);

        if (end >= 0 && cur > end) {
            pthread_mutex_lock(&g_jobs_mtx);
            job->chunks[idx].done = 1;
            pthread_mutex_unlock(&g_jobs_mtx);
            break;
        }

        int epoch_before = g_net_epoch;
        wc->write_offset = cur;
        wc->buf_used = 0;
        wc->io_err = 0;
        wc->aborted = 0;

        CURL *curl = curl_easy_init();
        if (!curl) {
            wc->io_err = ENOMEM;
            break;
        }
        struct curl_slist *hdrs = NULL;
        apply_common_curl_opts(curl, job, &hdrs);
        if (attempt > 0) {
            curl_easy_setopt(curl, CURLOPT_FRESH_CONNECT, 1L);
            curl_easy_setopt(curl, CURLOPT_FORBID_REUSE, 1L);
        }

        const char *target_url = (use_original_url || !job->effective_url[0]) ? job->url : job->effective_url;
        curl_easy_setopt(curl, CURLOPT_URL, target_url);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, worker_write_cb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, wc);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, worker_xfer_cb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, wc);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);

        char range_str[64];
        if (end >= 0) {
            snprintf(range_str, sizeof(range_str), "%lld-%lld", (long long)cur, (long long)end);
            curl_easy_setopt(curl, CURLOPT_RANGE, range_str);
        } else if (cur > 0 && job->accept_ranges) {
            curl_easy_setopt(curl, CURLOPT_RESUME_FROM_LARGE, (curl_off_t)cur);
        }

        CURLcode res = curl_easy_perform(curl);
        long http_code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        curl_slist_free_all(hdrs);
        curl_easy_cleanup(curl);

        /* Always flush any buffered bytes received before pause/disconnect */
        if (wc->buf_used > 0 && wc->io_err == 0) {
            flush_worker_buf(wc);
        }

        if (wc->aborted || job->pause_requested || job->cancel_requested || !g_keep_running) {
            break;
        }
        if (wc->io_err != 0) {
            pthread_mutex_lock(&g_jobs_mtx);
            snprintf(job->error, sizeof(job->error), "Disk yazma hatası (errno %d)", wc->io_err);
            pthread_mutex_unlock(&g_jobs_mtx);
            break;
        }

        /* Check completion */
        pthread_mutex_lock(&g_jobs_mtx);
        int64_t after = job->chunks[idx].current;
        pthread_mutex_unlock(&g_jobs_mtx);

        if (res == CURLE_OK && http_code >= 200 && http_code < 300) {
            if (end < 0 || after > end) {
                pthread_mutex_lock(&g_jobs_mtx);
                job->chunks[idx].done = 1;
                pthread_mutex_unlock(&g_jobs_mtx);
                break;
            }
        }

        if (http_code == 401 || http_code == 403 || http_code == 410) {
            use_original_url = 1;
        }

        int net_err = is_transient_net_curl_err(res);
        if (net_err && res == CURLE_COULDNT_RESOLVE_HOST) {
            ps5dl_refresh_dns();
        }

        if (attempt < max_retries) {
            pthread_mutex_lock(&g_jobs_mtx);
            job->chunks[idx].retries++;
            pthread_mutex_unlock(&g_jobs_mtx);
            ps5dl_log("[JOB %d] parça %d tekrar deneniyor (%d/%d, HTTP %ld, %s)",
                      job->id, idx, attempt + 1, max_retries, http_code, curl_easy_strerror(res));
            int wait_s = (attempt + 1) * 2;
            if (wait_s > 8) wait_s = 8;
            for (int w = 0; w < wait_s * 5; w++) {
                if (job->pause_requested || job->cancel_requested || !g_keep_running) break;
                if (g_net_epoch != epoch_before && g_net_online) break;
                usleep(200000);
            }
        } else {
            pthread_mutex_lock(&g_jobs_mtx);
            if (net_err) job->net_retry_pending = 1;
            if (!job->error[0]) {
                if (http_code >= 400)
                    snprintf(job->error, sizeof(job->error), "HTTP %ld hatası", http_code);
                else
                    snprintf(job->error, sizeof(job->error), "Aktarım hatası: %s", curl_easy_strerror(res));
            }
            pthread_mutex_unlock(&g_jobs_mtx);
        }
    }

    pthread_mutex_lock(&g_jobs_mtx);
    job->chunks[idx].active = 0;
    if (job->active_workers > 0) job->active_workers--;
    pthread_mutex_unlock(&g_jobs_mtx);

    free(wc->buf);
    free(wc);
    return NULL;
}

/* ==================== Job Manager Thread ==================== */
static void *job_manager_thread(void *arg) {
    DownloadJob *job = (DownloadJob *)arg;
    char err[MAX_ERR_LEN] = {0};

    pthread_mutex_lock(&g_jobs_mtx);
    int resuming = (job->num_chunks > 0 && job->filename[0] != '\0');
    job->state = JOB_PROBING;
    job->error[0] = '\0';
    job->pause_requested = 0;
    job->net_retry_pending = 0;
    job->speed_bps = 0;
    job->eta_sec = -1;
    job->updated_at = time(NULL);
    pthread_mutex_unlock(&g_jobs_mtx);

    ps5dl_log("[JOB %d] %s: %s", job->id, resuming ? "devam ettiriliyor" : "başlatılıyor", job->url);

    if (!resuming) {
        if (probe_url(job, err, sizeof(err)) != 0) {
            pthread_mutex_lock(&g_jobs_mtx);
            job->state = job->cancel_requested ? JOB_CANCELLED : JOB_FAILED;
            if (strncmp(err, "Bağlantı hatası:", 17) == 0 && !job->cancel_requested) {
                job->net_retry_pending = 1;
            }
            snprintf(job->error, sizeof(job->error), "%s", err);
            job->thread_running = 0;
            job->updated_at = time(NULL);
            save_state_locked();
            pthread_mutex_unlock(&g_jobs_mtx);
            ps5dl_log("[JOB %d] probe hatası: %s", job->id, err);
            return NULL;
        }
    } else {
        /* Refresh effective URL quietly if original URL is a redirector */
        char probe_err[MAX_ERR_LEN] = {0};
        probe_url(job, probe_err, sizeof(probe_err));
    }

    if (job->cancel_requested || !g_keep_running) {
        pthread_mutex_lock(&g_jobs_mtx);
        job->state = job->cancel_requested ? JOB_CANCELLED : JOB_PAUSED;
        job->thread_running = 0;
        save_state_locked();
        pthread_mutex_unlock(&g_jobs_mtx);
        return NULL;
    }

    if (ensure_dir_recursive(job->dest_dir) != 0) {
        pthread_mutex_lock(&g_jobs_mtx);
        job->state = JOB_FAILED;
        snprintf(job->error, sizeof(job->error), "Klasör oluşturulamadı: %s", job->dest_dir);
        job->thread_running = 0;
        save_state_locked();
        pthread_mutex_unlock(&g_jobs_mtx);
        return NULL;
    }

    char final_path[MAX_PATH_LEN], part_path[MAX_PATH_LEN];
    build_paths(job, final_path, sizeof(final_path), part_path, sizeof(part_path));

    /* Initialize chunks if fresh or .part disappeared */
    struct stat st;
    if (!resuming || stat(part_path, &st) != 0) {
        resuming = 0;
        pthread_mutex_lock(&g_jobs_mtx);
        job->downloaded = 0;
        int n = job->requested_conns;
        if (n < 1) n = 1;
        if (n > MAX_CONNS) n = MAX_CONNS;

        /* Use multi-range only when server supports ranges and file >= 2 MiB */
        if (!job->accept_ranges || job->total_size < (2LL * 1024 * 1024)) {
            n = 1;
        }
        job->num_chunks = n;
        if (n == 1) {
            job->chunks[0].index = 0;
            job->chunks[0].start = 0;
            job->chunks[0].end = (job->total_size > 0) ? (job->total_size - 1) : -1;
            job->chunks[0].current = 0;
            job->chunks[0].done = 0;
            job->chunks[0].active = 0;
            job->chunks[0].retries = 0;
        } else {
            int64_t chunk_sz = job->total_size / n;
            for (int i = 0; i < n; i++) {
                job->chunks[i].index = i;
                job->chunks[i].start = (int64_t)i * chunk_sz;
                job->chunks[i].end = (i == n - 1) ? (job->total_size - 1) : ((int64_t)(i + 1) * chunk_sz - 1);
                job->chunks[i].current = job->chunks[i].start;
                job->chunks[i].done = 0;
                job->chunks[i].active = 0;
                job->chunks[i].retries = 0;
            }
        }
        pthread_mutex_unlock(&g_jobs_mtx);
    } else if (!job->accept_ranges) {
        /* Cannot resume single-stream without Range support — restart cleanly */
        resuming = 0;
        pthread_mutex_lock(&g_jobs_mtx);
        job->downloaded = 0;
        job->chunks[0].current = 0;
        job->chunks[0].done = 0;
        pthread_mutex_unlock(&g_jobs_mtx);
    }

    int flags = O_RDWR | O_CREAT | (resuming ? 0 : O_TRUNC);
    int fd = open(part_path, flags, 0666);
    if (fd < 0) {
        pthread_mutex_lock(&g_jobs_mtx);
        job->state = JOB_FAILED;
        snprintf(job->error, sizeof(job->error), "Dosya açılamadı (errno %d)", errno);
        job->thread_running = 0;
        save_state_locked();
        pthread_mutex_unlock(&g_jobs_mtx);
        return NULL;
    }

    pthread_mutex_lock(&g_jobs_mtx);
    job->fd = fd;
    job->state = JOB_DOWNLOADING;
    job->last_speed_bytes = job->downloaded;
    job->last_speed_ms = ps5dl_now_ms();
    int num_chunks = job->num_chunks;
    save_state_locked();
    pthread_mutex_unlock(&g_jobs_mtx);

    ps5dl_log("[JOB %d] indiriliyor: %s (%lld bayt, %d bağlantı)",
              job->id, job->filename, (long long)job->total_size, num_chunks);

    /* Spawn chunk workers with 1 MiB stack each */
    pthread_t workers[MAX_CONNS];
    int spawned[MAX_CONNS];
    memset(spawned, 0, sizeof(spawned));

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, THREAD_STACK_SIZE);

    for (int i = 0; i < num_chunks; i++) {
        pthread_mutex_lock(&g_jobs_mtx);
        int already_done = job->chunks[i].done;
        pthread_mutex_unlock(&g_jobs_mtx);
        if (already_done) continue;

        WorkerCtx *wc = (WorkerCtx *)calloc(1, sizeof(WorkerCtx));
        if (!wc) continue;
        wc->job = job;
        wc->chunk_idx = i;
        if (pthread_create(&workers[i], &attr, chunk_worker_thread, wc) == 0) {
            spawned[i] = 1;
            usleep(40000);
        } else {
            free(wc);
        }
    }
    pthread_attr_destroy(&attr);

    /* Periodically persist state while workers run */
    int64_t last_save_ms = ps5dl_now_ms();
    while (1) {
        pthread_mutex_lock(&g_jobs_mtx);
        int active = job->active_workers;
        int64_t now = ps5dl_now_ms();
        int64_t dt = now - job->last_speed_ms;
        if (dt >= 800) {
            int64_t db = job->downloaded - job->last_speed_bytes;
            if (db < 0) db = 0;
            double inst = (double)db * 1000.0 / (double)dt;
            job->speed_bps = (job->speed_bps <= 1.0) ? inst : (job->speed_bps * 0.45 + inst * 0.55);
            job->last_speed_bytes = job->downloaded;
            job->last_speed_ms = now;
            if (job->total_size > 0 && job->speed_bps > 100.0) {
                int64_t rem = job->total_size - job->downloaded;
                job->eta_sec = rem > 0 ? (int64_t)((double)rem / job->speed_bps) : 0;
            } else {
                job->eta_sec = -1;
            }
        }
        if (now - last_save_ms >= 3000) {
            save_state_locked();
            last_save_ms = now;
        }
        pthread_mutex_unlock(&g_jobs_mtx);

        if (active == 0) break;
        usleep(250000);
    }

    for (int i = 0; i < num_chunks; i++) {
        if (spawned[i]) pthread_join(workers[i], NULL);
    }

    fsync(fd);
    close(fd);

    pthread_mutex_lock(&g_jobs_mtx);
    job->fd = -1;
    job->speed_bps = 0;
    job->eta_sec = -1;

    int all_done = 1;
    for (int i = 0; i < num_chunks; i++) {
        if (!job->chunks[i].done) { all_done = 0; break; }
    }

    if (job->cancel_requested) {
        job->state = JOB_CANCELLED;
        int del = job->delete_on_cancel;
        job->thread_running = 0;
        job->updated_at = time(NULL);
        save_state_locked();
        pthread_mutex_unlock(&g_jobs_mtx);
        if (del) unlink(part_path);
        ps5dl_log("[JOB %d] iptal edildi: %s", job->id, job->filename);
        return NULL;
    }

    if (job->pause_requested || !g_keep_running) {
        job->state = JOB_PAUSED;
        job->thread_running = 0;
        job->updated_at = time(NULL);
        save_state_locked();
        pthread_mutex_unlock(&g_jobs_mtx);
        ps5dl_log("[JOB %d] duraklatıldı: %s (%lld/%lld)",
                  job->id, job->filename, (long long)job->downloaded, (long long)job->total_size);
        return NULL;
    }

    if (all_done) {
        if (rename(part_path, final_path) != 0) {
            job->state = JOB_FAILED;
            snprintf(job->error, sizeof(job->error), "Dosya yeniden adlandırılamadı (errno %d)", errno);
            job->thread_running = 0;
            job->updated_at = time(NULL);
            save_state_locked();
            pthread_mutex_unlock(&g_jobs_mtx);
            return NULL;
        }
        if (job->total_size <= 0) job->total_size = job->downloaded;
        job->state = JOB_COMPLETED;
        job->eta_sec = 0;
        job->thread_running = 0;
        job->updated_at = time(NULL);
        char done_name[MAX_NAME_LEN];
        snprintf(done_name, sizeof(done_name), "%s", job->filename);
        save_state_locked();
        pthread_mutex_unlock(&g_jobs_mtx);
        ps5dl_notify("PS5DL: İndirme tamamlandı: %s", done_name);
        return NULL;
    }

    job->state = JOB_FAILED;
    if (!job->error[0]) snprintf(job->error, sizeof(job->error), "İndirme tamamlanamadı");
    job->thread_running = 0;
    job->updated_at = time(NULL);
    save_state_locked();
    pthread_mutex_unlock(&g_jobs_mtx);
    ps5dl_log("[JOB %d] hata: %s (%s)", job->id, job->filename, job->error);
    return NULL;
}

/* ==================== Queue Scheduler ==================== */
static void *scheduler_thread(void *arg) {
    (void)arg;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, THREAD_STACK_SIZE);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

    while (g_keep_running) {
        pthread_mutex_lock(&g_jobs_mtx);
        int active_jobs = 0;
        for (int i = 0; i < MAX_JOBS; i++) {
            if (g_job_used[i] && g_jobs[i].thread_running) active_jobs++;
        }
        if (active_jobs < MAX_CONCURRENT_JOBS) {
            for (int i = 0; i < MAX_JOBS && active_jobs < MAX_CONCURRENT_JOBS; i++) {
                if (g_job_used[i] && g_jobs[i].state == JOB_QUEUED && !g_jobs[i].thread_running) {
                    g_jobs[i].thread_running = 1;
                    g_jobs[i].state = JOB_PROBING;
                    if (pthread_create(&g_jobs[i].manager_thread, &attr, job_manager_thread, &g_jobs[i]) == 0) {
                        active_jobs++;
                    } else {
                        g_jobs[i].thread_running = 0;
                        g_jobs[i].state = JOB_FAILED;
                        snprintf(g_jobs[i].error, sizeof(g_jobs[i].error), "Thread oluşturulamadı");
                    }
                }
            }
        }
        pthread_mutex_unlock(&g_jobs_mtx);
        usleep(400000);
    }
    pthread_attr_destroy(&attr);
    return NULL;
}

/* ==================== State Persistence ==================== */
static void save_state_locked(void) {
    ensure_dir_recursive(g_data_dir);
    char path[MAX_PATH_LEN], tmp[MAX_PATH_LEN];
    snprintf(path, sizeof(path), "%s/state.dat", g_data_dir);
    snprintf(tmp, sizeof(tmp), "%s/state.dat.tmp", g_data_dir);

    FILE *fp = fopen(tmp, "wb");
    if (!fp) return;
    fprintf(fp, "PS5DL_V1\nNEXT_ID=%d\n", g_next_job_id);
    for (int i = 0; i < MAX_JOBS; i++) {
        if (!g_job_used[i]) continue;
        DownloadJob *j = &g_jobs[i];
        int st = (int)j->state;
        if (st == JOB_DOWNLOADING || st == JOB_PROBING) st = JOB_PAUSED;
        fprintf(fp, "JOB %d %d %d %d %d %d %lld %lld %ld\n",
                j->id, st, j->requested_conns, j->num_chunks, j->accept_ranges,
                j->skip_ssl, (long long)j->total_size, (long long)j->downloaded, (long)j->created_at);
        fprintf(fp, "URL %s\n", j->url);
        fprintf(fp, "EFF %s\n", j->effective_url);
        fprintf(fp, "DIR %s\n", j->dest_dir);
        fprintf(fp, "FIL %s\n", j->filename);
        fprintf(fp, "CUS %s\n", j->custom_filename);
        fprintf(fp, "ERR %s\n", j->error);
        /* encode newlines in headers as \x1F */
        fprintf(fp, "HDR ");
        for (const char *p = j->headers; *p; p++) {
            fputc((*p == '\n' || *p == '\r') ? 0x1F : *p, fp);
        }
        fputc('\n', fp);
        for (int c = 0; c < j->num_chunks && c < MAX_CONNS; c++) {
            fprintf(fp, "CHK %d %lld %lld %lld %d\n",
                    c, (long long)j->chunks[c].start, (long long)j->chunks[c].end,
                    (long long)j->chunks[c].current, j->chunks[c].done);
        }
        fprintf(fp, "ENDJOB\n");
    }
    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
    rename(tmp, path);
}

static void strip_nl(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = '\0';
}

static void load_state(void) {
    char path[MAX_PATH_LEN];
    snprintf(path, sizeof(path), "%s/state.dat", g_data_dir);
    FILE *fp = fopen(path, "rb");
    if (!fp) return;

    char line[MAX_URL_LEN + 64];
    if (!fgets(line, sizeof(line), fp) || strncmp(line, "PS5DL_V1", 8) != 0) {
        fclose(fp);
        return;
    }

    int slot = -1;
    while (fgets(line, sizeof(line), fp)) {
        strip_nl(line);
        if (strncmp(line, "NEXT_ID=", 8) == 0) {
            g_next_job_id = atoi(line + 8);
            if (g_next_job_id < 1) g_next_job_id = 1;
        } else if (strncmp(line, "JOB ", 4) == 0) {
            slot = -1;
            for (int i = 0; i < MAX_JOBS; i++) {
                if (!g_job_used[i]) { slot = i; break; }
            }
            if (slot < 0) continue;
            DownloadJob *j = &g_jobs[slot];
            memset(j, 0, sizeof(*j));
            j->fd = -1;
            j->eta_sec = -1;
            int st = 0;
            long long tsz = -1, dsz = 0;
            long created = 0;
            if (sscanf(line + 4, "%d %d %d %d %d %d %lld %lld %ld",
                       &j->id, &st, &j->requested_conns, &j->num_chunks,
                       &j->accept_ranges, &j->skip_ssl, &tsz, &dsz, &created) == 9) {
                j->state = (JobState)st;
                if (j->state == JOB_DOWNLOADING || j->state == JOB_PROBING) j->state = JOB_PAUSED;
                j->total_size = tsz;
                j->downloaded = dsz;
                j->created_at = (time_t)created;
                j->updated_at = j->created_at;
                if (j->num_chunks > MAX_CONNS) j->num_chunks = MAX_CONNS;
                g_job_used[slot] = 1;
                if (j->id >= g_next_job_id) g_next_job_id = j->id + 1;
            } else {
                slot = -1;
            }
        } else if (slot >= 0) {
            DownloadJob *j = &g_jobs[slot];
            if (strncmp(line, "URL ", 4) == 0) snprintf(j->url, sizeof(j->url), "%s", line + 4);
            else if (strncmp(line, "EFF ", 4) == 0) snprintf(j->effective_url, sizeof(j->effective_url), "%s", line + 4);
            else if (strncmp(line, "DIR ", 4) == 0) snprintf(j->dest_dir, sizeof(j->dest_dir), "%s", line + 4);
            else if (strncmp(line, "FIL ", 4) == 0) snprintf(j->filename, sizeof(j->filename), "%s", line + 4);
            else if (strncmp(line, "CUS ", 4) == 0) snprintf(j->custom_filename, sizeof(j->custom_filename), "%s", line + 4);
            else if (strncmp(line, "ERR ", 4) == 0) snprintf(j->error, sizeof(j->error), "%s", line + 4);
            else if (strncmp(line, "HDR ", 4) == 0) {
                snprintf(j->headers, sizeof(j->headers), "%s", line + 4);
                for (char *p = j->headers; *p; p++) if (*p == 0x1F) *p = '\n';
            } else if (strncmp(line, "CHK ", 4) == 0) {
                int idx = 0, done = 0;
                long long s = 0, e = -1, c = 0;
                if (sscanf(line + 4, "%d %lld %lld %lld %d", &idx, &s, &e, &c, &done) == 5 &&
                    idx >= 0 && idx < MAX_CONNS) {
                    j->chunks[idx].index = idx;
                    j->chunks[idx].start = s;
                    j->chunks[idx].end = e;
                    j->chunks[idx].current = c;
                    j->chunks[idx].done = done;
                }
            } else if (strcmp(line, "ENDJOB") == 0) {
                slot = -1;
            }
        }
    }
    fclose(fp);
    ps5dl_log("[STATE] kaydedilmiş görevler yüklendi");
}

/* ==================== Public API ==================== */
int dl_init(void) {
    ensure_dir_recursive(g_data_dir);
    ensure_dir_recursive(g_default_dest);
    memset(g_jobs, 0, sizeof(g_jobs));
    memset(g_job_used, 0, sizeof(g_job_used));
    for (int i = 0; i < MAX_JOBS; i++) g_jobs[i].fd = -1;
    load_state();

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, THREAD_STACK_SIZE);
    if (pthread_create(&g_sched_thread, &attr, scheduler_thread, NULL) == 0) {
        g_sched_started = 1;
    }
    pthread_attr_destroy(&attr);
    return 0;
}

void dl_shutdown(void) {
    pthread_mutex_lock(&g_jobs_mtx);
    for (int i = 0; i < MAX_JOBS; i++) {
        if (g_job_used[i] && g_jobs[i].thread_running) {
            g_jobs[i].pause_requested = 1;
        }
    }
    pthread_mutex_unlock(&g_jobs_mtx);

    /* Wait up to 4 seconds for active jobs to flush & pause cleanly */
    for (int w = 0; w < 20; w++) {
        pthread_mutex_lock(&g_jobs_mtx);
        int running = 0;
        for (int i = 0; i < MAX_JOBS; i++) {
            if (g_job_used[i] && g_jobs[i].thread_running) running++;
        }
        pthread_mutex_unlock(&g_jobs_mtx);
        if (running == 0) break;
        usleep(200000);
    }

    if (g_sched_started) {
        pthread_join(g_sched_thread, NULL);
        g_sched_started = 0;
    }

    pthread_mutex_lock(&g_jobs_mtx);
    save_state_locked();
    pthread_mutex_unlock(&g_jobs_mtx);
}

int dl_add_job(const char *url, const char *dest_dir, const char *custom_filename,
               int connections, const char *headers, int skip_ssl,
               char *err_out, size_t err_len) {
    if (!url || (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)) {
        snprintf(err_out, err_len, "URL http:// veya https:// ile başlamalı");
        return -1;
    }
    char dir[MAX_PATH_LEN];
    if (dest_dir && dest_dir[0]) {
        snprintf(dir, sizeof(dir), "%s", dest_dir);
    } else {
        snprintf(dir, sizeof(dir), "%s", g_default_dest);
    }
    size_t dlen = strlen(dir);
    while (dlen > 1 && dir[dlen - 1] == '/') dir[--dlen] = '\0';

    if (!is_allowed_dir(dir)) {
        snprintf(err_out, err_len, "İzin verilmeyen hedef klasör: %s", dir);
        return -1;
    }

    if (connections < 1) connections = DEFAULT_CONNS;
    if (connections > MAX_CONNS) connections = MAX_CONNS;

    pthread_mutex_lock(&g_jobs_mtx);
    int slot = -1;
    for (int i = 0; i < MAX_JOBS; i++) {
        if (!g_job_used[i]) { slot = i; break; }
    }
    if (slot < 0) {
        /* Try reclaiming oldest completed/cancelled slot */
        for (int i = 0; i < MAX_JOBS; i++) {
            if (g_job_used[i] && !g_jobs[i].thread_running &&
                (g_jobs[i].state == JOB_COMPLETED || g_jobs[i].state == JOB_CANCELLED)) {
                slot = i;
                break;
            }
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_jobs_mtx);
        snprintf(err_out, err_len, "Görev listesi dolu (maks %d); bitenleri temizleyin", MAX_JOBS);
        return -1;
    }

    DownloadJob *j = &g_jobs[slot];
    memset(j, 0, sizeof(*j));
    j->id = g_next_job_id++;
    j->state = JOB_QUEUED;
    j->fd = -1;
    j->total_size = -1;
    j->eta_sec = -1;
    j->requested_conns = connections;
    j->skip_ssl = skip_ssl ? 1 : 0;
    j->created_at = time(NULL);
    j->updated_at = j->created_at;
    snprintf(j->url, sizeof(j->url), "%s", url);
    snprintf(j->dest_dir, sizeof(j->dest_dir), "%s", dir);
    if (custom_filename && custom_filename[0]) {
        sanitize_filename(custom_filename, j->custom_filename, sizeof(j->custom_filename));
    }
    if (headers && headers[0]) {
        snprintf(j->headers, sizeof(j->headers), "%s", headers);
    }
    g_job_used[slot] = 1;
    int id = j->id;
    save_state_locked();
    pthread_mutex_unlock(&g_jobs_mtx);

    ps5dl_log("[JOB %d] kuyruğa eklendi (%d bağl.): %s", id, connections, url);
    return id;
}

int dl_pause_job(int id) {
    pthread_mutex_lock(&g_jobs_mtx);
    DownloadJob *j = find_job_locked(id);
    if (!j) { pthread_mutex_unlock(&g_jobs_mtx); return -1; }
    j->net_retry_pending = 0;
    if (j->state == JOB_QUEUED) {
        j->state = JOB_PAUSED;
        j->updated_at = time(NULL);
        save_state_locked();
    } else if (j->state == JOB_DOWNLOADING || j->state == JOB_PROBING) {
        j->pause_requested = 1;
    }
    pthread_mutex_unlock(&g_jobs_mtx);
    return 0;
}

int dl_resume_job(int id) {
    pthread_mutex_lock(&g_jobs_mtx);
    DownloadJob *j = find_job_locked(id);
    if (!j) { pthread_mutex_unlock(&g_jobs_mtx); return -1; }
    if (!j->thread_running && (j->state == JOB_PAUSED || j->state == JOB_FAILED || j->state == JOB_CANCELLED)) {
        j->pause_requested = 0;
        j->cancel_requested = 0;
        j->error[0] = '\0';
        j->state = JOB_QUEUED;
        j->updated_at = time(NULL);
        save_state_locked();
    }
    pthread_mutex_unlock(&g_jobs_mtx);
    return 0;
}

int dl_cancel_job(int id, int delete_files) {
    char part_path[MAX_PATH_LEN] = {0};
    int unlink_now = 0;

    pthread_mutex_lock(&g_jobs_mtx);
    DownloadJob *j = find_job_locked(id);
    if (!j) { pthread_mutex_unlock(&g_jobs_mtx); return -1; }
    if (j->thread_running) {
        j->cancel_requested = 1;
        j->delete_on_cancel = delete_files ? 1 : 0;
    } else {
        if (delete_files && j->filename[0]) {
            build_paths(j, NULL, 0, part_path, sizeof(part_path));
            unlink_now = 1;
        }
        j->state = JOB_CANCELLED;
        j->num_chunks = 0;
        j->downloaded = 0;
        j->updated_at = time(NULL);
        save_state_locked();
    }
    pthread_mutex_unlock(&g_jobs_mtx);

    if (unlink_now && part_path[0]) unlink(part_path);
    return 0;
}

int dl_remove_job(int id) {
    pthread_mutex_lock(&g_jobs_mtx);
    for (int i = 0; i < MAX_JOBS; i++) {
        if (g_job_used[i] && g_jobs[i].id == id) {
            if (g_jobs[i].thread_running) {
                g_jobs[i].cancel_requested = 1;
                g_jobs[i].delete_on_cancel = 1;
                pthread_mutex_unlock(&g_jobs_mtx);
                return 0;
            }
            g_job_used[i] = 0;
            save_state_locked();
            pthread_mutex_unlock(&g_jobs_mtx);
            return 0;
        }
    }
    pthread_mutex_unlock(&g_jobs_mtx);
    return -1;
}

int dl_clear_done(void) {
    pthread_mutex_lock(&g_jobs_mtx);
    for (int i = 0; i < MAX_JOBS; i++) {
        if (g_job_used[i] && !g_jobs[i].thread_running &&
            (g_jobs[i].state == JOB_COMPLETED || g_jobs[i].state == JOB_CANCELLED || g_jobs[i].state == JOB_FAILED)) {
            g_job_used[i] = 0;
        }
    }
    save_state_locked();
    pthread_mutex_unlock(&g_jobs_mtx);
    return 0;
}

void dl_on_network_recovered(void) {
    int requeued = 0;
    pthread_mutex_lock(&g_jobs_mtx);
    for (int i = 0; i < MAX_JOBS; i++) {
        if (!g_job_used[i] || g_jobs[i].thread_running) continue;
        DownloadJob *j = &g_jobs[i];
        if (j->state == JOB_FAILED && j->net_retry_pending && !j->pause_requested && !j->cancel_requested) {
            j->net_retry_pending = 0;
            j->error[0] = '\0';
            j->state = JOB_QUEUED;
            j->updated_at = time(NULL);
            requeued++;
            ps5dl_log("[NET] [JOB %d] ağ düzeldiği için otomatik devam ettiriliyor: %s", j->id, j->filename);
        }
    }
    if (requeued > 0) save_state_locked();
    pthread_mutex_unlock(&g_jobs_mtx);
}

/* ==================== Dynamic String Builder ==================== */
typedef struct {
    char  *data;
    size_t len;
    size_t cap;
} StrBuf;

static int sb_ensure(StrBuf *sb, size_t extra) {
    if (sb->len + extra + 1 <= sb->cap) return 0;
    size_t ncap = sb->cap ? sb->cap * 2 : 16384;
    while (ncap < sb->len + extra + 1) ncap *= 2;
    char *nd = (char *)realloc(sb->data, ncap);
    if (!nd) return -1;
    sb->data = nd;
    sb->cap = ncap;
    return 0;
}

static void sb_appendf(StrBuf *sb, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need > 0 && sb_ensure(sb, (size_t)need) == 0) {
        vsnprintf(sb->data + sb->len, sb->cap - sb->len, fmt, ap2);
        sb->len += (size_t)need;
    }
    va_end(ap2);
}

static void append_storage_entry(StrBuf *sb, int *first, const char *label, const char *path) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) return;
    struct statvfs sv;
    if (statvfs(path, &sv) != 0) return;
    uint64_t total = (uint64_t)sv.f_blocks * (uint64_t)sv.f_frsize;
    uint64_t avail = (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
    if (total < (16ULL * 1024ULL * 1024ULL)) return;
    sb_appendf(sb, "%s{\"label\":\"%s\",\"path\":\"%s\",\"total\":%llu,\"free\":%llu}",
               (*first) ? "" : ",", label, path,
               (unsigned long long)total, (unsigned long long)avail);
    *first = 0;
}

char *dl_build_status_json(void) {
    StrBuf sb = {0};
    char ip[64];
    ps5dl_get_local_ip(ip, sizeof(ip));

    sb_appendf(&sb, "{\"version\":\"%s\",\"ip\":\"%s\",\"port\":%d,\"default_dest\":\"%s\",\"storage\":[",
               PS5DL_VERSION, ip, g_listen_port, g_default_dest);
    int first_st = 1;
#ifdef PS5_BUILD
    append_storage_entry(&sb, &first_st, "Dahili SSD (/data)", "/data");
    append_storage_entry(&sb, &first_st, "USB 0 (/mnt/usb0)", "/mnt/usb0");
    append_storage_entry(&sb, &first_st, "USB 1 (/mnt/usb1)", "/mnt/usb1");
    append_storage_entry(&sb, &first_st, "M.2 / Harici (/mnt/ext0)", "/mnt/ext0");
#else
    append_storage_entry(&sb, &first_st, "Yerel Disk", g_default_dest);
#endif
    sb_appendf(&sb, "],\"jobs\":[");

    pthread_mutex_lock(&g_jobs_mtx);
    double total_speed = 0.0;
    int active_count = 0;
    int first_job = 1;

    /* Emit newest jobs first */
    int order[MAX_JOBS];
    int n_used = 0;
    for (int i = 0; i < MAX_JOBS; i++) {
        if (g_job_used[i]) order[n_used++] = i;
    }
    for (int a = 0; a < n_used; a++) {
        for (int b = a + 1; b < n_used; b++) {
            if (g_jobs[order[b]].id > g_jobs[order[a]].id) {
                int tmp = order[a]; order[a] = order[b]; order[b] = tmp;
            }
        }
    }

    for (int k = 0; k < n_used; k++) {
        DownloadJob *j = &g_jobs[order[k]];
        if (j->state == JOB_DOWNLOADING) {
            total_speed += j->speed_bps;
            active_count++;
        }
        char url_e[MAX_URL_LEN * 2];
        char dir_e[MAX_PATH_LEN * 2];
        char fil_e[MAX_NAME_LEN * 2];
        char err_e[MAX_ERR_LEN * 2];
        json_escape(j->url, url_e, sizeof(url_e));
        json_escape(j->dest_dir, dir_e, sizeof(dir_e));
        json_escape(j->filename[0] ? j->filename : (j->custom_filename[0] ? j->custom_filename : "Hazırlanıyor..."),
                    fil_e, sizeof(fil_e));
        json_escape(j->error, err_e, sizeof(err_e));

        double pct = 0.0;
        if (j->state == JOB_COMPLETED) pct = 100.0;
        else if (j->total_size > 0) {
            pct = (double)j->downloaded * 100.0 / (double)j->total_size;
            if (pct > 100.0) pct = 100.0;
        }

        sb_appendf(&sb,
            "%s{\"id\":%d,\"state\":\"%s\",\"url\":\"%s\",\"dest_dir\":\"%s\",\"filename\":\"%s\","
            "\"error\":\"%s\",\"total_size\":%lld,\"downloaded\":%lld,\"percent\":%.2f,"
            "\"speed_bps\":%.0f,\"eta_sec\":%lld,\"conns\":%d,\"active_workers\":%d,"
            "\"accept_ranges\":%s,\"chunks\":[",
            first_job ? "" : ",",
            j->id, dl_state_name(j->state), url_e, dir_e, fil_e, err_e,
            (long long)j->total_size, (long long)j->downloaded, pct,
            j->speed_bps, (long long)j->eta_sec, j->num_chunks ? j->num_chunks : j->requested_conns,
            j->active_workers, j->accept_ranges ? "true" : "false");
        first_job = 0;

        for (int c = 0; c < j->num_chunks && c < MAX_CONNS; c++) {
            int64_t len = (j->chunks[c].end >= j->chunks[c].start)
                              ? (j->chunks[c].end - j->chunks[c].start + 1) : 0;
            int64_t got = j->chunks[c].current - j->chunks[c].start;
            if (got < 0) got = 0;
            if (len > 0 && got > len) got = len;
            double cpct = j->chunks[c].done ? 100.0 : (len > 0 ? (double)got * 100.0 / (double)len : 0.0);
            sb_appendf(&sb, "%s{\"p\":%.1f,\"a\":%d,\"d\":%d}",
                       c ? "," : "", cpct, j->chunks[c].active, j->chunks[c].done);
        }
        sb_appendf(&sb, "]}");
    }
    pthread_mutex_unlock(&g_jobs_mtx);

    char pkg_json[4096];
    pkg_installer_append_status_json(pkg_json, sizeof(pkg_json));
    sb_appendf(&sb, "],\"total_speed_bps\":%.0f,\"active_count\":%d,\"pkg_install\":%s}",
               total_speed, active_count, pkg_json);
    return sb.data;
}

char *dl_build_files_json(const char *dir) {
    StrBuf sb = {0};
    char target[MAX_PATH_LEN];
    if (dir && dir[0]) snprintf(target, sizeof(target), "%s", dir);
    else snprintf(target, sizeof(target), "%s", g_default_dest);
    size_t tlen = strlen(target);
    while (tlen > 1 && target[tlen - 1] == '/') target[--tlen] = '\0';

    if (!is_allowed_dir(target)) {
        sb_appendf(&sb, "{\"error\":\"İzin verilmeyen klasör\",\"files\":[]}");
        return sb.data;
    }

    char dir_e[MAX_PATH_LEN * 2];
    json_escape(target, dir_e, sizeof(dir_e));
    sb_appendf(&sb, "{\"dir\":\"%s\",\"files\":[", dir_e);

    DIR *dp = opendir(target);
    if (dp) {
        struct dirent *de;
        int first = 1;
        while ((de = readdir(dp)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
            char full[MAX_PATH_LEN];
            snprintf(full, sizeof(full), "%s/%s", target, de->d_name);
            struct stat st;
            if (lstat(full, &st) != 0) continue;
            char name_e[MAX_NAME_LEN * 2], full_e[MAX_PATH_LEN * 2];
            json_escape(de->d_name, name_e, sizeof(name_e));
            json_escape(full, full_e, sizeof(full_e));
            sb_appendf(&sb, "%s{\"name\":\"%s\",\"path\":\"%s\",\"size\":%lld,\"is_dir\":%s,\"mtime\":%ld}",
                       first ? "" : ",", name_e, full_e, (long long)st.st_size,
                       S_ISDIR(st.st_mode) ? "true" : "false", (long)st.st_mtime);
            first = 0;
        }
        closedir(dp);
    }
    sb_appendf(&sb, "]}");
    return sb.data;
}

int dl_delete_file(const char *path, char *err_out, size_t err_len) {
    if (!is_allowed_file_path(path)) {
        snprintf(err_out, err_len, "Bu dosya silinemez (güvenlik kısıtlaması)");
        return -1;
    }
    struct stat st;
    if (lstat(path, &st) != 0) {
        snprintf(err_out, err_len, "Dosya bulunamadı");
        return -1;
    }
    if (S_ISDIR(st.st_mode)) {
        snprintf(err_out, err_len, "Klasör silme desteklenmiyor, sadece tek dosya silinebilir");
        return -1;
    }
    if (unlink(path) != 0) {
        snprintf(err_out, err_len, "Silinemedi (errno %d)", errno);
        return -1;
    }
    ps5dl_log("[FILES] silindi: %s", path);
    return 0;
}
