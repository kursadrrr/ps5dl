#ifndef PS5DL_H
#define PS5DL_H

#include <pthread.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <time.h>

#define PS5DL_VERSION       "1.1.2"
#define PS5DL_PORT          8787
#define PS5DL_DATA_DIR      "/data/ps5dl"
#define PS5DL_DEFAULT_DEST  "/data/homebrew"

#define MAX_JOBS            64
#define MAX_CONNS           16
#define DEFAULT_CONNS       8
#define MAX_CONCURRENT_JOBS 2
#define MAX_URL_LEN         4096
#define MAX_PATH_LEN        1024
#define MAX_NAME_LEN        256
#define MAX_HEADERS_LEN     2048
#define MAX_ERR_LEN         256
#define WORKER_BUF_SIZE     (256 * 1024)
#define THREAD_STACK_SIZE   (1024 * 1024)

typedef enum {
    JOB_QUEUED = 0,
    JOB_PROBING,
    JOB_DOWNLOADING,
    JOB_PAUSED,
    JOB_COMPLETED,
    JOB_FAILED,
    JOB_CANCELLED
} JobState;

typedef struct {
    int      index;
    int64_t  start;
    int64_t  end;       /* inclusive; -1 for unknown/single-stream */
    int64_t  current;   /* next byte offset to write (start..end+1) */
    int      done;
    int      active;
    int      retries;
} ChunkState;

typedef struct {
    int        id;
    JobState   state;
    char       url[MAX_URL_LEN];
    char       effective_url[MAX_URL_LEN];
    char       dest_dir[MAX_PATH_LEN];
    char       filename[MAX_NAME_LEN];
    char       custom_filename[MAX_NAME_LEN];
    char       headers[MAX_HEADERS_LEN];
    char       error[MAX_ERR_LEN];
    int        skip_ssl;
    int        requested_conns;
    int        num_chunks;
    int        accept_ranges;
    int64_t    total_size;      /* -1 if unknown */
    int64_t    downloaded;
    double     speed_bps;
    int64_t    eta_sec;
    int        active_workers;
    time_t     created_at;
    time_t     updated_at;

    /* runtime control flags */
    volatile int pause_requested;
    volatile int cancel_requested;
    volatile int delete_on_cancel;
    int        net_retry_pending;
    int        thread_running;
    pthread_t  manager_thread;

    /* speed tracking */
    int64_t    last_speed_bytes;
    int64_t    last_speed_ms;

    /* chunks */
    ChunkState chunks[MAX_CONNS];
    int        fd;
} DownloadJob;

/* Global run flag */
extern volatile int g_keep_running;
extern volatile int g_rebind_http;
extern volatile int g_net_online;
extern volatile int g_net_epoch;
extern char g_data_dir[MAX_PATH_LEN];
extern char g_default_dest[MAX_PATH_LEN];
extern int  g_listen_port;

/* notify.c */
void ps5dl_notify(const char *fmt, ...);
void ps5dl_get_local_ip(char *out, size_t out_len);
void ps5dl_refresh_dns(void);
void ps5dl_log(const char *fmt, ...);
void ps5dl_get_logs_json(char *out, size_t out_len);
int64_t ps5dl_now_ms(void);

/* json_util.c */
size_t json_escape(const char *src, char *dst, size_t dst_size);
int json_get_string(const char *json, const char *key, char *out, size_t out_size);
int json_get_int(const char *json, const char *key, int *out);
int json_get_bool(const char *json, const char *key, int *out);
void url_decode(const char *src, char *dst, size_t dst_size);
void sanitize_filename(const char *src, char *dst, size_t dst_size);
int is_allowed_dir(const char *path);
int is_allowed_file_path(const char *path);
int ensure_dir_recursive(const char *path);

/* downloader.c */
int  dl_init(void);
void dl_shutdown(void);
int  dl_add_job(const char *url, const char *dest_dir, const char *custom_filename,
                int connections, const char *headers, int skip_ssl, char *err_out, size_t err_len);
int  dl_pause_job(int id);
int  dl_resume_job(int id);
int  dl_cancel_job(int id, int delete_files);
int  dl_remove_job(int id);
int  dl_clear_done(void);
void dl_on_network_recovered(void);
char *dl_build_status_json(void);
char *dl_build_files_json(const char *dir);
int  dl_delete_file(const char *path, char *err_out, size_t err_len);
const char *dl_state_name(JobState st);

/* http_server.c */
int  http_server_run(int port);

/* pkg_installer.c */
typedef struct {
    int     active;
    char    state[24];
    char    path[MAX_PATH_LEN];
    char    filename[MAX_NAME_LEN];
    char    content_id[64];
    char    status_text[160];
    char    error[MAX_ERR_LEN];
    char    stream_token[128];
    int     error_code;
    double  percent;
    int64_t copied_bytes;
    int64_t total_bytes;
} PkgInstallState;

void pkg_installer_init(void);
int  pkg_installer_start(const char *path, char *err_out, size_t err_len);
void pkg_installer_clear_status(void);
int  pkg_stream_lookup(const char *token, char *path_out, size_t path_len, int64_t *size_out);
void pkg_installer_append_status_json(char *out, size_t out_len);

#endif /* PS5DL_H */
