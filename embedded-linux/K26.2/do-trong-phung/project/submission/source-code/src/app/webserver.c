#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <limits.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <syslog.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <time.h>
#include "system_state.h"
#include "gw_relay.h"

#define HEADER_MAX 2048U
#define BODY_MAX 4096U
#define REQUEST_TIMEOUT_MS 5000

static int remaining_ms(const struct timespec *deadline)
{
    struct timespec now;
    long long ms;
    clock_gettime(CLOCK_MONOTONIC, &now);
    ms = (long long)(deadline->tv_sec - now.tv_sec) * 1000LL +
         (deadline->tv_nsec - now.tv_nsec) / 1000000LL;
    if (ms <= 0)
        return 0;
    return ms > INT_MAX ? INT_MAX : (int)ms;
}

static int wait_fd(int fd, short events, const struct timespec *deadline)
{
    struct pollfd p = { .fd = fd, .events = events };
    for (;;) {
        int timeout = remaining_ms(deadline);
        int ret;
        if (!timeout)
            return 0;
        ret = poll(&p, 1, timeout);
        if (ret < 0 && errno == EINTR)
            continue;
        if (ret <= 0)
            return ret;
        if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            if (!(p.revents & events)) {
                errno = ECONNRESET;
                return -1;
            }
        }
        if (p.revents & events)
            return 1;
    }
}

static int send_all(int fd, const char *buf, size_t len)
{
    size_t done = 0;
    while (done < len) {
        ssize_t n = send(fd, buf + done, len - done, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd p = { .fd = fd, .events = POLLOUT };
            int ret;
            do { ret = poll(&p, 1, 2000); } while (ret < 0 && errno == EINTR);
            if (ret > 0)
                continue;
            if (!ret)
                errno = ETIMEDOUT;
            return -1;
        }
        if (n <= 0)
            return -1;
        done += (size_t)n;
    }
    return 0;
}

static int respond(int fd, int code, const char *reason, const char *body)
{
    char header[320];
    size_t len = strlen(body);
    int n = snprintf(header, sizeof(header),
        "HTTP/1.1 %d %s\r\nContent-Type: text/html; charset=utf-8\r\n"
        "Content-Length: %zu\r\nX-Content-Type-Options: nosniff\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
        code, reason, len);
    if (n < 0 || (size_t)n >= sizeof(header)) {
        errno = EOVERFLOW;
        return -1;
    }
    if (send_all(fd, header, (size_t)n) < 0)
        return -1;
    return send_all(fd, body, len);
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int decode_component(char *s)
{
    char *r = s, *w = s;
    while (*r) {
        unsigned char value;
        if (*r == '+') {
            value = ' ';
            r++;
        } else if (*r == '%') {
            int hi, lo;
            if (!r[1] || !r[2] || (hi = hexval(r[1])) < 0 ||
                (lo = hexval(r[2])) < 0)
                return -1;
            value = (unsigned char)((hi << 4) | lo);
            r += 3;
        } else {
            value = (unsigned char)*r++;
        }
        if (value == 0 || value < 0x20 || value == 0x7f)
            return -1;
        *w++ = (char)value;
    }
    *w = '\0';
    return 0;
}

static int get_form_value(const char *body, const char *key,
                          char *out, size_t capacity)
{
    char copy[BODY_MAX + 1];
    char *save = NULL, *item;
    int found = 0;

    if (strlen(body) > BODY_MAX || capacity == 0)
        return -1;
    memcpy(copy, body, strlen(body) + 1);
    for (item = strtok_r(copy, "&", &save); item;
         item = strtok_r(NULL, "&", &save)) {
        char *equal = strchr(item, '=');
        if (!equal)
            return -1;
        *equal++ = '\0';
        if (decode_component(item) < 0 || decode_component(equal) < 0)
            return -1;
        if (!strcmp(item, key)) {
            if (found || strlen(equal) >= capacity)
                return -1;
            memcpy(out, equal, strlen(equal) + 1);
            found = 1;
        }
    }
    return found ? 0 : -1;
}

static int read_request(int fd, char *request, size_t capacity,
                        size_t *header_len, size_t *body_len)
{
    struct timespec deadline;
    size_t used = 0;
    char *end;
    int content_length_seen = 0;

    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += REQUEST_TIMEOUT_MS / 1000;
    deadline.tv_nsec += (REQUEST_TIMEOUT_MS % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000L;
    }

    for (;;) {
        ssize_t n;
        int ready;
        if (used >= HEADER_MAX || used >= capacity - 1)
            return -2;
        ready = wait_fd(fd, POLLIN, &deadline);
        if (ready <= 0)
            return -1;
        n = recv(fd, request + used, capacity - used - 1, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        used += (size_t)n;
        request[used] = '\0';
        end = strstr(request, "\r\n\r\n");
        if (end)
            break;
    }

    *header_len = (size_t)(end - request) + 4;
    if (*header_len > HEADER_MAX)
        return -2;

    {
        char *line = strstr(request, "\r\n");
        char *cursor;
        if (!line)
            return -1;
        cursor = line + 2;
        while (cursor < end) {
            char *next = strstr(cursor, "\r\n");
            char *colon;
            if (!next || next == cursor)
                return -1;
            *next = '\0';
            colon = strchr(cursor, ':');
            if (!colon)
                return -1;
            *colon++ = '\0';
            while (*colon == ' ' || *colon == '\t') colon++;
            if (!strcasecmp(cursor, "Content-Length")) {
                char *tail;
                unsigned long parsed;
                if (content_length_seen)
                    return -1;
                char *digit, *value_end = colon + strlen(colon);
                while (value_end > colon &&
                       (value_end[-1] == ' ' || value_end[-1] == '\t'))
                    *--value_end = '\0';
                for (digit = colon; *digit; digit++) {
                    if (*digit < '0' || *digit > '9')
                        break;
                }
                if (digit == colon || *digit)
                    return -1;
                errno = 0;
                parsed = strtoul(colon, &tail, 10);
                while (*tail == ' ' || *tail == '\t') tail++;
                if (errno || tail == colon || *tail || parsed > BODY_MAX)
                    return parsed > BODY_MAX ? -2 : -1;
                *body_len = (size_t)parsed;
                content_length_seen = 1;
            } else if (!strcasecmp(cursor, "Transfer-Encoding")) {
                return -1;
            }
            cursor = next + 2;
        }
    }

    while (used - *header_len < *body_len) {
        ssize_t n;
        int ready = wait_fd(fd, POLLIN, &deadline);
        if (ready <= 0)
            return -1;
        if (used >= capacity - 1)
            return -2;
        n = recv(fd, request + used, capacity - used - 1, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        used += (size_t)n;
    }
    request[used] = '\0';
    return 0;
}

static int valid_ssid(const char *ssid)
{
    size_t i, len = strnlen(ssid, 33);
    if (!len || len > 32)
        return 0;
    for (i = 0; i < len; i++)
        if ((unsigned char)ssid[i] < 0x20 || (unsigned char)ssid[i] == 0x7f)
            return 0;
    return 1;
}

static int valid_password(const char *password)
{
    size_t i, len = strnlen(password, 65);
    if (len == 0)
        return 1;
    if (len >= 8 && len <= 63)
        return 1;
    if (len == 64) {
        for (i = 0; i < len; i++)
            if (hexval(password[i]) < 0)
                return 0;
        return 1;
    }
    return 0;
}

static void html_escape(const char *input, char *output, size_t capacity)
{
    size_t used = 0;
    const char *replacement;
    while (*input && used + 1 < capacity) {
        replacement = NULL;
        switch (*input) {
        case '&': replacement = "&amp;"; break;
        case '<': replacement = "&lt;"; break;
        case '>': replacement = "&gt;"; break;
        case '"': replacement = "&quot;"; break;
        case '\'': replacement = "&#39;"; break;
        default: break;
        }
        if (replacement) {
            size_t length = strlen(replacement);
            if (length >= capacity - used)
                break;
            memcpy(output + used, replacement, length);
            used += length;
        } else {
            output[used++] = *input;
        }
        input++;
    }
    output[used] = '\0';
}

static const char *wifi_form =
"<!doctype html><html><head><meta name='viewport' content='width=device-width'>"
"<meta charset='utf-8'><title>Smart Config</title></head><body><h2>Cấu hình Wi-Fi</h2>"
"<form method='POST' action='/wifi-config'>"
"<label>Tên Wi-Fi</label><br><input name='ssid' maxlength='32' required><br>"
"<label>Mật khẩu (để trống nếu mạng mở)</label><br>"
"<input name='password' type='password' maxlength='64'><br>"
"<button type='submit'>Kết nối</button></form></body></html>";

static void serve_client(int fd)
{
    char req[HEADER_MAX + BODY_MAX + 1] = {0};
    char method[8] = {0}, path[128] = {0}, version[16] = {0};
    size_t hlen = 0, blen = 0;
    int parsed = read_request(fd, req, sizeof(req), &hlen, &blen);
    char *line_end;

    if (parsed == -2) {
        (void)respond(fd, 413, "Payload Too Large", "Yêu cầu vượt giới hạn");
        return;
    }
    if (parsed < 0) {
        (void)respond(fd, 400, "Bad Request", "Yêu cầu không hợp lệ hoặc không đầy đủ");
        return;
    }
    line_end = strstr(req, "\r\n");
    if (!line_end) {
        (void)respond(fd, 400, "Bad Request", "Sai dòng yêu cầu");
        return;
    }
    *line_end = '\0';
    {
        char extra;
        size_t i;
        if (sscanf(req, "%7s %127s %15s %c", method, path, version, &extra) != 3 ||
            (strcmp(version, "HTTP/1.1") && strcmp(version, "HTTP/1.0")) ||
            path[0] != '/') {
            (void)respond(fd, 400, "Bad Request", "Sai dòng yêu cầu HTTP");
            return;
        }
        for (i = 0; path[i]; i++) {
            if ((unsigned char)path[i] <= 0x20 || (unsigned char)path[i] >= 0x7f) {
                (void)respond(fd, 400, "Bad Request", "Đường dẫn HTTP không hợp lệ");
                return;
            }
        }
    }
    {
        char *query = strchr(path, '?');
        if (query) *query = '\0';
    }

    if (!strcmp(method, "GET") && !strcmp(path, "/")) {
        system_snapshot_t snapshot;
        char page[2048], ssid_html[192], ip_html[64];
        state_snapshot(&snapshot);
        html_escape(snapshot.ssid, ssid_html, sizeof(ssid_html));
        html_escape(snapshot.ip, ip_html, sizeof(ip_html));
        if (snapshot.wifi_state == WIFI_SOFT_AP) {
            (void)respond(fd, 200, "OK", wifi_form);
        } else {
            int n = snprintf(page, sizeof(page),
                "<!doctype html><html><meta charset='utf-8'><h2>IoT Gateway</h2>"
                "<p>Wi-Fi: %s</p><p>IP: %s</p><p>Trạng thái: %d</p>"
                "<p>Relay 1: %s | Relay 2: %s | Relay 3: %s | Relay 4: %s</p>"
                "<form method='POST' action='/relay/1'><select name='state'><option value='on'>ON</option><option value='off'>OFF</option></select><button>Relay 1</button></form>"
                "<form method='POST' action='/relay/2'><select name='state'><option value='on'>ON</option><option value='off'>OFF</option></select><button>Relay 2</button></form>"
                "<form method='POST' action='/relay/3'><select name='state'><option value='on'>ON</option><option value='off'>OFF</option></select><button>Relay 3</button></form>"
                "<form method='POST' action='/relay/4'><select name='state'><option value='on'>ON</option><option value='off'>OFF</option></select><button>Relay 4</button></form></html>",
                ssid_html, ip_html,
                snapshot.wifi_state,
                snapshot.relay_state[0] ? "ON" : "OFF",
                snapshot.relay_state[1] ? "ON" : "OFF",
                snapshot.relay_state[2] ? "ON" : "OFF",
                snapshot.relay_state[3] ? "ON" : "OFF");
            if (n < 0 || (size_t)n >= sizeof(page))
                (void)respond(fd, 500, "Internal Server Error", "Không tạo được giao diện");
            else
                (void)respond(fd, 200, "OK", page);
        }
        return;
    }

    if (!strcmp(method, "POST") && !strcmp(path, "/wifi-config")) {
        wifi_request_t cfg = {0};
        char body[BODY_MAX + 1] = {0};
        memcpy(body, req + hlen, blen);
        if (get_form_value(body, "ssid", cfg.ssid, sizeof(cfg.ssid)) < 0 ||
            get_form_value(body, "password", cfg.password, sizeof(cfg.password)) < 0 ||
            !valid_ssid(cfg.ssid) || !valid_password(cfg.password)) {
            (void)respond(fd, 400, "Bad Request", "Tên Wi-Fi hoặc mật khẩu không hợp lệ");
            secure_zero(&cfg, sizeof(cfg));
            return;
        }
        pthread_mutex_lock(&g_state_mutex);
        if (!g_state.running) {
            pthread_mutex_unlock(&g_state_mutex);
            secure_zero(&cfg, sizeof(cfg));
            (void)respond(fd, 503, "Service Unavailable", "Gateway đang dừng");
            return;
        }
        if (g_state.wifi_state != WIFI_SOFT_AP) {
            pthread_mutex_unlock(&g_state_mutex);
            secure_zero(&cfg, sizeof(cfg));
            (void)respond(fd, 409, "Conflict", "Chỉ được cấu hình Wi-Fi trong chế độ Soft AP");
            return;
        }
        secure_zero(&g_state.request_wifi, sizeof(g_state.request_wifi));
        g_state.request_wifi = cfg;
        g_state.wifi_config_pending = true;
        pthread_cond_signal(&g_state_cond);
        pthread_mutex_unlock(&g_state_mutex);
        secure_zero(&cfg, sizeof(cfg));
        if (respond(fd, 202, "Accepted", "Đã nhận cấu hình. Gateway đang kết nối lại...") < 0)
            syslog(LOG_WARNING, "Client đóng kết nối trước khi nhận phản hồi cấu hình Wi-Fi");
        return;
    }

    if (!strcmp(method, "POST") && !strncmp(path, "/relay/", 7)) {
        char *id_text = path + 7, *tail, *digit;
        unsigned long id;
        char body[BODY_MAX + 1] = {0}, requested[8] = {0};
        struct relay_ioctl_data data;
        int ret, saved_errno;

        for (digit = id_text; *digit; digit++) {
            if (*digit < '0' || *digit > '9')
                break;
        }
        errno = 0;
        id = strtoul(id_text, &tail, 10);
        if (errno || !*id_text || *digit || *tail || id < 1 || id > GW_RELAY_COUNT) {
            (void)respond(fd, 400, "Bad Request", "Mã relay không hợp lệ");
            return;
        }
        memcpy(body, req + hlen, blen);
        if (get_form_value(body, "state", requested, sizeof(requested)) < 0 ||
            (strcmp(requested, "on") && strcmp(requested, "off"))) {
            (void)respond(fd, 400, "Bad Request", "Trạng thái relay không hợp lệ");
            return;
        }
        pthread_mutex_lock(&g_state_mutex);
        if (!g_state.running || g_state.wifi_state != WIFI_CONNECTED) {
            pthread_mutex_unlock(&g_state_mutex);
            (void)respond(fd, 409, "Conflict", "Điều khiển relay chỉ khả dụng khi Wi-Fi Station đã kết nối");
            return;
        }
        pthread_mutex_unlock(&g_state_mutex);
        data.id = (__u32)id;
        data.state = !strcmp(requested, "on") ? GW_RELAY_ON : GW_RELAY_OFF;
        if (pthread_mutex_lock(&g_relay_fd_mutex) != 0) {
            (void)respond(fd, 500, "Internal Server Error", "Không khóa được thiết bị relay");
            return;
        }
        do {
            ret = ioctl(g_relay_fd, GW_RELAY_IOC_SET, &data);
        } while (ret < 0 && errno == EINTR);
        saved_errno = errno;
        pthread_mutex_unlock(&g_relay_fd_mutex);
        if (ret < 0) {
            syslog(LOG_ERR, "Điều khiển relay %lu thất bại: %s", id, strerror(saved_errno));
            (void)respond(fd, saved_errno == EINVAL ? 400 : 500,
                          saved_errno == EINVAL ? "Bad Request" : "Internal Server Error",
                          "Driver relay báo lỗi");
            return;
        }
        pthread_mutex_lock(&g_state_mutex);
        g_state.relay_state[id - 1] = (int)data.state;
        pthread_mutex_unlock(&g_state_mutex);
        (void)respond(fd, 200, "OK", "Đã cập nhật relay. <a href='/'>Quay lại</a>");
        return;
    }
    (void)respond(fd, 404, "Not Found", "Không tìm thấy đường dẫn");
}

int webserver_open_listener(void)
{
    int fd, yes = 1;
    struct sockaddr_in addr = {
        .sin_family = AF_INET, .sin_port = htons(8080),
        .sin_addr.s_addr = htonl(INADDR_ANY)
    };
    fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) < 0 ||
        bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(fd, 8) < 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

void *webserver_thread(void *arg)
{
    struct pollfd p = { .fd = g_listen_fd, .events = POLLIN };
    (void)arg;
    while (state_is_running()) {
        int ret = poll(&p, 1, 500);
        if (ret < 0 && errno != EINTR) {
            syslog(LOG_ERR, "poll socket máy chủ web thất bại: %s", strerror(errno));
            break;
        }
        if (ret > 0 && (p.revents & POLLIN)) {
            int client = accept4(g_listen_fd, NULL, NULL, SOCK_CLOEXEC);
            if (client >= 0) {
                struct timeval timeout = { .tv_sec = 2, .tv_usec = 0 };
                if (setsockopt(client, SOL_SOCKET, SO_SNDTIMEO,
                               &timeout, sizeof(timeout)) < 0) {
                    syslog(LOG_WARNING, "Không đặt được timeout gửi HTTP: %s", strerror(errno));
                    close(client);
                } else {
                    serve_client(client);
                    close(client);
                }
            } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                syslog(LOG_WARNING, "accept HTTP thất bại: %s", strerror(errno));
            }
        } else if (ret > 0 && (p.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            syslog(LOG_ERR, "Socket lắng nghe HTTP gặp lỗi");
            break;
        }
        state_heartbeat(WEBSERVER_THREAD_INDEX);
    }
    return NULL;
}
