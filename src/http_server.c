#include "ps5dl.h"
#include "assets_index_html.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define MAX_REQ_SIZE (128 * 1024)

static int send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

static void send_response(int fd, int status, const char *status_text,
                          const char *content_type, const void *body, size_t body_len) {
    char hdr[1024];
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
        "Access-Control-Allow-Headers: Content-Type\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n",
        status, status_text, content_type, body_len);
    if (hlen > 0) send_all(fd, hdr, (size_t)hlen);
    if (body && body_len > 0) send_all(fd, body, body_len);
}

static void send_json(int fd, int status, const char *json) {
    const char *st = (status == 200) ? "OK" : (status == 400 ? "Bad Request" :
                     (status == 404 ? "Not Found" : "Internal Server Error"));
    send_response(fd, status, st, "application/json; charset=utf-8", json, strlen(json));
}

static void get_query_param(const char *query, const char *key, char *out, size_t out_len) {
    out[0] = '\0';
    if (!query || !key) return;
    size_t klen = strlen(key);
    const char *p = query;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t part_len = amp ? (size_t)(amp - p) : strlen(p);
        if (part_len > klen + 1 && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            char raw[MAX_PATH_LEN];
            size_t vlen = part_len - (klen + 1);
            if (vlen >= sizeof(raw)) vlen = sizeof(raw) - 1;
            memcpy(raw, p + klen + 1, vlen);
            raw[vlen] = '\0';
            url_decode(raw, out, out_len);
            return;
        }
        if (!amp) break;
        p = amp + 1;
    }
}

/* Serve one /pkgstream/<token> request with Date + Last-Modified + keep-alive support
 * required by PS5 ShellCore's HTTP/1.1 downloader. Returns 1 to keep connection alive. */
static int serve_pkg_stream(int cfd, const char *method, const char *token, const char *req_hdrs, const char *hdr_end) {
    int keep_alive = 1;
    const char *conn_hdr = strcasestr(req_hdrs, "\r\nConnection:");
    if (conn_hdr && conn_hdr < hdr_end) {
        const char *eol = strstr(conn_hdr + 2, "\r\n");
        size_t clen = eol ? (size_t)(eol - (conn_hdr + 13)) : 32;
        char cval[64] = {0};
        if (clen >= sizeof(cval)) clen = sizeof(cval) - 1;
        memcpy(cval, conn_hdr + 13, clen);
        if (strcasestr(cval, "close")) keep_alive = 0;
    }
    const char *conn_tok = keep_alive ? "keep-alive" : "close";

    char file_path[MAX_PATH_LEN];
    int64_t fsize = 0;
    if (pkg_stream_lookup(token, file_path, sizeof(file_path), &fsize) != 0) {
        char hdr[256];
        int hlen = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: %s\r\n\r\n", conn_tok);
        if (hlen > 0) send_all(cfd, hdr, (size_t)hlen);
        return keep_alive;
    }

    int fd = open(file_path, O_RDONLY);
    if (fd < 0) {
        char hdr[256];
        int hlen = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: %s\r\n\r\n", conn_tok);
        if (hlen > 0) send_all(cfd, hdr, (size_t)hlen);
        return 0;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        close(fd);
        return 0;
    }
    int64_t total = (int64_t)st.st_size;
    int64_t start = 0, end = total - 1;
    int is_range = 0;

    /* Parse Range: bytes=start-end (case-insensitive) */
    const char *rng = strcasestr(req_hdrs, "\r\nRange:");
    if (rng && rng < hdr_end) {
        const char *b = strcasestr(rng + 8, "bytes=");
        if (b && b < hdr_end) {
            b += 6;
            while (b < hdr_end && (*b == ' ' || *b == '\t')) b++;
            if (*b == '-') {
                int64_t suffix = strtoll(b + 1, NULL, 10);
                if (suffix > 0) {
                    start = (suffix < total) ? (total - suffix) : 0;
                    end = total - 1;
                    is_range = 1;
                }
            } else {
                char *dash = NULL;
                int64_t s = strtoll(b, &dash, 10);
                if (dash && *dash == '-') {
                    start = s;
                    if (dash[1] >= '0' && dash[1] <= '9') {
                        end = strtoll(dash + 1, NULL, 10);
                    } else {
                        end = total - 1;
                    }
                    is_range = 1;
                }
            }
        }
    }

    if (is_range && (start < 0 || start >= total || end < start)) {
        char hdr[256];
        int hlen = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 416 Range Not Satisfiable\r\n"
            "Content-Range: bytes */%lld\r\n"
            "Content-Length: 0\r\n"
            "Connection: %s\r\n\r\n", (long long)total, conn_tok);
        if (hlen > 0) send_all(cfd, hdr, (size_t)hlen);
        close(fd);
        return keep_alive;
    }
    if (end >= total) end = total - 1;
    int64_t send_len = end - start + 1;

    struct timeval tv;
    tv.tv_sec = 60;
    tv.tv_usec = 0;
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    char datestr[64] = "Thu, 26 Nov 2026 00:00:00 GMT";
    time_t now = time(NULL);
    struct tm tmv;
    if (gmtime_r(&now, &tmv) != NULL) {
        strftime(datestr, sizeof(datestr), "%a, %d %b %Y %H:%M:%S GMT", &tmv);
    }

    char hdr[768];
    int hlen;
    if (is_range) {
        hlen = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 206 Partial Content\r\n"
            "Date: %s\r\n"
            "Last-Modified: Wed, 01 Jan 2025 00:00:00 GMT\r\n"
            "Content-Type: application/octet-stream\r\n"
            "Accept-Ranges: bytes\r\n"
            "Content-Range: bytes %lld-%lld/%lld\r\n"
            "Content-Length: %lld\r\n"
            "Content-Disposition: attachment; filename=\"package.pkg\"\r\n"
            "Access-Control-Allow-Origin: *\r\n"
            "Connection: %s\r\n\r\n",
            datestr, (long long)start, (long long)end, (long long)total, (long long)send_len, conn_tok);
    } else {
        hlen = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\n"
            "Date: %s\r\n"
            "Last-Modified: Wed, 01 Jan 2025 00:00:00 GMT\r\n"
            "Content-Type: application/octet-stream\r\n"
            "Accept-Ranges: bytes\r\n"
            "Content-Length: %lld\r\n"
            "Content-Disposition: attachment; filename=\"package.pkg\"\r\n"
            "Access-Control-Allow-Origin: *\r\n"
            "Connection: %s\r\n\r\n",
            datestr, (long long)send_len, conn_tok);
    }
    if (hlen <= 0 || send_all(cfd, hdr, (size_t)hlen) != 0) {
        close(fd);
        return 0;
    }

    if (strcmp(method, "HEAD") == 0) {
        close(fd);
        return keep_alive;
    }

    const size_t chunk_sz = 256 * 1024;
    uint8_t *sbuf = (uint8_t *)malloc(chunk_sz);
    if (!sbuf) { close(fd); return 0; }

    int64_t pos = start;
    int64_t rem = send_len;
    int ok = 1;
    while (rem > 0 && g_keep_running) {
        size_t want = (rem > (int64_t)chunk_sz) ? chunk_sz : (size_t)rem;
        ssize_t n = pread(fd, sbuf, want, (off_t)pos);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            ok = 0;
            break;
        }
        if (send_all(cfd, sbuf, (size_t)n) != 0) { ok = 0; break; }
        pos += n;
        rem -= n;
    }
    free(sbuf);
    close(fd);
    return (ok && keep_alive) ? 1 : 0;
}

static void *client_thread(void *arg) {
    int cfd = *(int *)arg;
    free(arg);

    struct timeval tv;
    tv.tv_sec = 10;
    tv.tv_usec = 0;
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char *buf = (char *)malloc(MAX_REQ_SIZE + 1);
    if (!buf) { close(cfd); return NULL; }

    size_t buffered = 0;
    for (int req_idx = 0; req_idx < 1024 && g_keep_running; req_idx++) {
        size_t total = buffered;
        char *hdr_end = (total > 0) ? strstr(buf, "\r\n\r\n") : NULL;
        size_t content_length = 0;

        while (!hdr_end && total < MAX_REQ_SIZE) {
            ssize_t n = recv(cfd, buf + total, MAX_REQ_SIZE - total, 0);
            if (n <= 0) break;
            total += (size_t)n;
            buf[total] = '\0';
            hdr_end = strstr(buf, "\r\n\r\n");
        }
        if (!hdr_end) break;

        const char *cl = strcasestr(buf, "\r\nContent-Length:");
        if (cl && cl < hdr_end) {
            long v = strtol(cl + 17, NULL, 10);
            if (v > 0 && (size_t)v < MAX_REQ_SIZE) content_length = (size_t)v;
        }
        size_t header_bytes = (size_t)((hdr_end + 4) - buf);
        while (total - header_bytes < content_length && total < MAX_REQ_SIZE) {
            ssize_t n = recv(cfd, buf + total, MAX_REQ_SIZE - total, 0);
            if (n <= 0) break;
            total += (size_t)n;
            buf[total] = '\0';
        }
        size_t consumed = header_bytes + content_length;
        if (consumed > total) consumed = total;

        char method[16] = {0};
        char raw_path[2048] = {0};
        if (sscanf(buf, "%15s %2047s", method, raw_path) != 2) {
            send_json(cfd, 400, "{\"error\":\"Geçersiz istek\"}");
            break;
        }

        char *body = hdr_end + 4;
        char *query = strchr(raw_path, '?');
        if (query) { *query++ = '\0'; }

        if ((strcmp(method, "GET") == 0 || strcmp(method, "HEAD") == 0) && strncmp(raw_path, "/pkgstream/", 11) == 0) {
            int keep = serve_pkg_stream(cfd, method, raw_path + 11, buf, hdr_end);
            if (!keep) break;
            if (total > consumed) {
                memmove(buf, buf + consumed, total - consumed);
                buffered = total - consumed;
                buf[buffered] = '\0';
            } else {
                buffered = 0;
            }
            continue;
        }

        if (strcmp(method, "OPTIONS") == 0) {
            send_response(cfd, 204, "No Content", "text/plain", NULL, 0);
        } else if ((strcmp(method, "GET") == 0 || strcmp(method, "HEAD") == 0) && (strcmp(raw_path, "/") == 0 || strcmp(raw_path, "/index.html") == 0)) {
        if (strcmp(method, "HEAD") == 0)
            send_response(cfd, 200, "OK", "text/html; charset=utf-8", NULL, 0);
        else
            send_response(cfd, 200, "OK", "text/html; charset=utf-8", assets_index_html, assets_index_html_len);
    } else if (strcmp(method, "GET") == 0 && strcmp(raw_path, "/api/status") == 0) {
        char *json = dl_build_status_json();
        if (json) {
            send_json(cfd, 200, json);
            free(json);
        } else {
            send_json(cfd, 500, "{\"error\":\"Bellek yetersiz\"}");
        }
    } else if (strcmp(method, "GET") == 0 && strcmp(raw_path, "/api/files") == 0) {
        char dir[MAX_PATH_LEN];
        get_query_param(query, "dir", dir, sizeof(dir));
        char *json = dl_build_files_json(dir);
        if (json) {
            send_json(cfd, 200, json);
            free(json);
        } else {
            send_json(cfd, 500, "{\"error\":\"Bellek yetersiz\"}");
        }
    } else if (strcmp(method, "GET") == 0 && strcmp(raw_path, "/api/logs") == 0) {
        char *lbuf = (char *)malloc(65536);
        if (lbuf) {
            ps5dl_get_logs_json(lbuf, 65536);
            send_json(cfd, 200, lbuf);
            free(lbuf);
        } else {
            send_json(cfd, 500, "{\"error\":\"Bellek yetersiz\"}");
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(raw_path, "/api/add") == 0) {
        char url[MAX_URL_LEN] = {0};
        char dest[MAX_PATH_LEN] = {0};
        char fname[MAX_NAME_LEN] = {0};
        char hdrs[MAX_HEADERS_LEN] = {0};
        int conns = DEFAULT_CONNS;
        int skip_ssl = 0;

        json_get_string(body, "url", url, sizeof(url));
        json_get_string(body, "dest_dir", dest, sizeof(dest));
        json_get_string(body, "filename", fname, sizeof(fname));
        json_get_string(body, "headers", hdrs, sizeof(hdrs));
        json_get_int(body, "connections", &conns);
        json_get_bool(body, "skip_ssl", &skip_ssl);

        char err[MAX_ERR_LEN] = {0};
        int id = dl_add_job(url, dest, fname, conns, hdrs, skip_ssl, err, sizeof(err));
        if (id > 0) {
            char resp[128];
            snprintf(resp, sizeof(resp), "{\"ok\":true,\"id\":%d}", id);
            send_json(cfd, 200, resp);
        } else {
            char err_e[MAX_ERR_LEN * 2], resp[MAX_ERR_LEN * 2 + 64];
            json_escape(err, err_e, sizeof(err_e));
            snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}", err_e);
            send_json(cfd, 400, resp);
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(raw_path, "/api/pause") == 0) {
        int id = 0;
        if (json_get_int(body, "id", &id) == 0 && dl_pause_job(id) == 0)
            send_json(cfd, 200, "{\"ok\":true}");
        else
            send_json(cfd, 400, "{\"ok\":false,\"error\":\"Görev bulunamadı\"}");
    } else if (strcmp(method, "POST") == 0 && strcmp(raw_path, "/api/resume") == 0) {
        int id = 0;
        if (json_get_int(body, "id", &id) == 0 && dl_resume_job(id) == 0)
            send_json(cfd, 200, "{\"ok\":true}");
        else
            send_json(cfd, 400, "{\"ok\":false,\"error\":\"Görev bulunamadı\"}");
    } else if (strcmp(method, "POST") == 0 && strcmp(raw_path, "/api/cancel") == 0) {
        int id = 0, del = 1;
        json_get_bool(body, "delete_files", &del);
        if (json_get_int(body, "id", &id) == 0 && dl_cancel_job(id, del) == 0)
            send_json(cfd, 200, "{\"ok\":true}");
        else
            send_json(cfd, 400, "{\"ok\":false,\"error\":\"Görev bulunamadı\"}");
    } else if (strcmp(method, "POST") == 0 && strcmp(raw_path, "/api/remove") == 0) {
        int id = 0;
        if (json_get_int(body, "id", &id) == 0 && dl_remove_job(id) == 0)
            send_json(cfd, 200, "{\"ok\":true}");
        else
            send_json(cfd, 400, "{\"ok\":false,\"error\":\"Görev bulunamadı\"}");
    } else if (strcmp(method, "POST") == 0 && strcmp(raw_path, "/api/clear_done") == 0) {
        dl_clear_done();
        send_json(cfd, 200, "{\"ok\":true}");
    } else if (strcmp(method, "POST") == 0 && strcmp(raw_path, "/api/files/delete") == 0) {
        char path[MAX_PATH_LEN] = {0}, err[MAX_ERR_LEN] = {0};
        json_get_string(body, "path", path, sizeof(path));
        if (dl_delete_file(path, err, sizeof(err)) == 0) {
            send_json(cfd, 200, "{\"ok\":true}");
        } else {
            char err_e[MAX_ERR_LEN * 2], resp[MAX_ERR_LEN * 2 + 64];
            json_escape(err, err_e, sizeof(err_e));
            snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}", err_e);
            send_json(cfd, 400, resp);
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(raw_path, "/api/install_pkg") == 0) {
        char path[MAX_PATH_LEN] = {0}, err[MAX_ERR_LEN] = {0};
        json_get_string(body, "path", path, sizeof(path));
        if (pkg_installer_start(path, err, sizeof(err)) == 0) {
            send_json(cfd, 200, "{\"ok\":true}");
        } else {
            char err_e[MAX_ERR_LEN * 2], resp[MAX_ERR_LEN * 2 + 64];
            json_escape(err, err_e, sizeof(err_e));
            snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}", err_e);
            send_json(cfd, 400, resp);
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(raw_path, "/api/install_pkg_clear") == 0) {
        pkg_installer_clear_status();
        send_json(cfd, 200, "{\"ok\":true}");
    } else if (strcmp(method, "POST") == 0 && strcmp(raw_path, "/api/shutdown") == 0) {
        send_json(cfd, 200, "{\"ok\":true,\"message\":\"PS5DL kapatılıyor\"}");
        g_keep_running = 0;
        } else {
            send_json(cfd, 404, "{\"error\":\"Bulunamadı\"}");
        }
        break;
    }

    free(buf);
    close(cfd);
    return NULL;
}

int http_server_run(int port) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, THREAD_STACK_SIZE);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

    int notified = 0;
    while (g_keep_running) {
        g_rebind_http = 0;
        int sfd = socket(AF_INET, SOCK_STREAM, 0);
        if (sfd < 0) {
            ps5dl_log("[HTTP] socket hatası: errno %d", errno);
            sleep(1);
            continue;
        }
        int opt = 1;
        setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons((uint16_t)port);

        if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
            ps5dl_log("[HTTP] bind(%d) hatası: errno %d", port, errno);
            close(sfd);
            sleep(1);
            continue;
        }
        if (listen(sfd, 32) != 0) {
            ps5dl_log("[HTTP] listen hatası: errno %d", errno);
            close(sfd);
            sleep(1);
            continue;
        }

        char ip[64];
        ps5dl_get_local_ip(ip, sizeof(ip));
        ps5dl_log("[HTTP] dinleniyor: http://%s:%d/", ip, port);
        if (!notified) {
            ps5dl_notify("PS5DL hazır: http://%s:%d", ip, port);
            notified = 1;
        }

        int err_streak = 0;
        while (g_keep_running && !g_rebind_http) {
            struct pollfd pfd_in;
            pfd_in.fd = sfd;
            pfd_in.events = POLLIN;
            pfd_in.revents = 0;
            int pr = poll(&pfd_in, 1, 500);
            if (pr == 0) continue;
            if (pr < 0) {
                if (errno == EINTR) continue;
                ps5dl_log("[HTTP] poll hatası (errno %d), soket yenileniyor...", errno);
                break;
            }
            if (pfd_in.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                ps5dl_log("[HTTP] soket kapandı (revents=0x%x), yenileniyor...", pfd_in.revents);
                break;
            }

            struct sockaddr_in caddr;
            socklen_t clen = sizeof(caddr);
            int cfd = accept(sfd, (struct sockaddr *)&caddr, &clen);
            if (cfd < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
                if (++err_streak >= 5) {
                    ps5dl_log("[HTTP] accept hatası (errno %d), soket yenileniyor...", errno);
                    break;
                }
                usleep(100000);
                continue;
            }
            err_streak = 0;
            int *pfd = (int *)malloc(sizeof(int));
            if (!pfd) { close(cfd); continue; }
            *pfd = cfd;
            pthread_t tid;
            if (pthread_create(&tid, &attr, client_thread, pfd) != 0) {
                free(pfd);
                close(cfd);
            }
        }

        close(sfd);
        if (g_keep_running) {
            ps5dl_log("[HTTP] uyku/ağ kesintisi sonrası port %d yeniden açılıyor...", port);
            sleep(2);
        }
    }

    pthread_attr_destroy(&attr);
    return 0;
}
