#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <syslog.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include "system_state.h"
#include "gw_relay.h"

#define HEADER_MAX 2048
#define BODY_MAX 4096

static int send_all(int fd, const char *buf, size_t len)
{
    size_t done = 0;
    while (done < len) {
        ssize_t n = send(fd, buf + done, len - done, MSG_NOSIGNAL);
        if (n <= 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

static void respond(int fd, int code, const char *reason, const char *body)
{
    char header[256];
    size_t len = strlen(body);
    int n = snprintf(header, sizeof(header),
        "HTTP/1.1 %d %s\r\nContent-Type: text/html; charset=utf-8\r\n"
        "Content-Length: %zu\r\nConnection: close\r\n\r\n", code, reason, len);
    if (n < 0 || (size_t)n >= sizeof(header))
        return;
    if (send_all(fd, header, (size_t)n) < 0) {
        syslog(LOG_WARNING, "Gửi phần đầu phản hồi HTTP thất bại");
        return;
    }
    if (send_all(fd, body, len) < 0)
        syslog(LOG_WARNING, "Gửi nội dung phản hồi HTTP thất bại");
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void decode(char *s)
{
    char *r = s, *w = s;
    while (*r) {
        if (*r == '+') { *w++ = ' '; r++; }
        else if (*r == '%' && hexval(r[1]) >= 0 && hexval(r[2]) >= 0) {
            *w++ = (char)((hexval(r[1]) << 4) | hexval(r[2]));
            r += 3;
        } else *w++ = *r++;
    }
    *w = '\0';
}

static int get_form_value(const char *body, const char *key, char *out, size_t cap)
{
    char copy[BODY_MAX + 1], *save = NULL, *item;
    snprintf(copy, sizeof(copy), "%s", body);
    for (item = strtok_r(copy, "&", &save); item;
         item = strtok_r(NULL, "&", &save)) {
        char *eq = strchr(item, '=');
        if (!eq) continue;
        *eq++ = '\0';
        decode(item);
        decode(eq);
        if (!strcmp(item, key)) {
            if (strlen(eq) >= cap) return -1;
            snprintf(out, cap, "%s", eq);
            return 0;
        }
    }
    return -1;
}

static const char *wifi_form =
"<!doctype html><html><meta name='viewport' content='width=device-width'>"
"<title>Smart Config</title><h2>Configure Wi-Fi</h2>"
"<form method='POST' action='/wifi-config'>"
"<label>SSID</label><br><input name='ssid' maxlength='32' required><br>"
"<label>Password</label><br><input name='password' type='password' maxlength='64'>"
"<br><button type='submit'>Connect</button></form></html>";

static void serve_client(int fd)
{
    char req[HEADER_MAX + BODY_MAX + 1] = {0};
    char method[8] = {0}, path[128] = {0};
    size_t used = 0, hlen = 0, blen = 0;
    struct pollfd p = {.fd = fd, .events = POLLIN};
    int header_found = 0;

    while (used < HEADER_MAX) {
        int pr = poll(&p, 1, 2000);
        ssize_t n;
        if (pr <= 0) break;
        n = recv(fd, req + used, sizeof(req) - used - 1, 0);
        if (n <= 0) break;
        used += (size_t)n;
        req[used] = '\0';
        char *end = strstr(req, "\r\n\r\n");
        if (end) { hlen = (size_t)(end - req) + 4; header_found = 1; break; }
    }
    if (!header_found || hlen > HEADER_MAX ||
        sscanf(req, "%7s %127s", method, path) != 2) {
        respond(fd, 400, "Bad Request", "Bad request");
        return;
    }

    char *cl = strcasestr(req, "Content-Length:");
    if (cl) blen = (size_t)strtoul(cl + strlen("Content-Length:"), NULL, 10);
    if (blen > BODY_MAX) {
        respond(fd, 413, "Payload Too Large", "Payload too large");
        return;
    }
    while (used - hlen < blen) {
        int pr = poll(&p, 1, 2000);
        ssize_t n;
        if (pr <= 0) break;
        n = recv(fd, req + used, sizeof(req) - used - 1, 0);
        if (n <= 0) break;
        used += (size_t)n;
    }
    req[used] = '\0';
    if (used - hlen < blen) {
        respond(fd, 400, "Bad Request", "Incomplete request body");
        return;
    }

    if (!strcmp(method, "GET") && !strcmp(path, "/")) {
        system_snapshot_t s;
        char page[2048];
        state_snapshot(&s);
        if (s.wifi_state == WIFI_SOFT_AP) {
            respond(fd, 200, "OK", wifi_form);
        } else {
            snprintf(page, sizeof(page),
                "<html><h2>IoT Gateway</h2><p>SSID: %s</p><p>IP: %s</p>"
                "<p>Wi-Fi state: %d</p>"
                "<form method='POST' action='/relay/1'><select name='state'><option value='on'>ON</option><option value='off'>OFF</option></select><button>Relay 1</button></form>"
                "<form method='POST' action='/relay/2'><select name='state'><option value='on'>ON</option><option value='off'>OFF</option></select><button>Relay 2</button></form>"
                "<form method='POST' action='/relay/3'><select name='state'><option value='on'>ON</option><option value='off'>OFF</option></select><button>Relay 3</button></form>"
                "<form method='POST' action='/relay/4'><select name='state'><option value='on'>ON</option><option value='off'>OFF</option></select><button>Relay 4</button></form></html>",
                s.ssid, s.ip, s.wifi_state);
            respond(fd, 200, "OK", page);
        }
        return;
    }

    if (!strcmp(method, "POST") && !strcmp(path, "/wifi-config")) {
        wifi_request_t cfg = {0};
        char body[BODY_MAX + 1] = {0};
        memcpy(body, req + hlen, blen);
        if (get_form_value(body, "ssid", cfg.ssid, sizeof(cfg.ssid)) ||
            get_form_value(body, "password", cfg.password, sizeof(cfg.password)) ||
            !cfg.ssid[0]) {
            respond(fd, 400, "Bad Request", "Invalid Wi-Fi credentials");
            secure_zero(&cfg, sizeof(cfg));
            return;
        }
        pthread_mutex_lock(&g_state_mutex);
        g_state.request_wifi = cfg;
        g_state.wifi_config_pending = true;
        pthread_cond_signal(&g_state_cond);
        pthread_mutex_unlock(&g_state_mutex);
        secure_zero(&cfg, sizeof(cfg));
        respond(fd, 200, "OK", "<html>Configuration received. Reconnecting...</html>");
        return;
    }

    if (!strcmp(method, "POST") && !strncmp(path, "/relay/", 7)) {
        int id = atoi(path + 7);
        char body[BODY_MAX + 1] = {0}, state[8] = {0};
        struct relay_ioctl_data d;
        int ret, saved_errno;
        memcpy(body, req + hlen, blen);
        if (id < 1 || id > 4 ||
            get_form_value(body, "state", state, sizeof(state)) ||
            (strcmp(state, "on") && strcmp(state, "off"))) {
            respond(fd, 400, "Bad Request", "Invalid relay request");
            return;
        }
        d.id = (unsigned int)id;
        d.state = !strcmp(state, "on") ? GW_RELAY_ON : GW_RELAY_OFF;
        pthread_mutex_lock(&g_relay_fd_mutex);
        ret = ioctl(g_relay_fd, GW_RELAY_IOC_SET, &d);
        saved_errno = errno;
        pthread_mutex_unlock(&g_relay_fd_mutex);
        if (ret < 0) {
            respond(fd, saved_errno == EINVAL ? 400 : 500,
                    saved_errno == EINVAL ? "Bad Request" : "Internal Server Error",
                    "Relay driver error");
            return;
        }
        pthread_mutex_lock(&g_state_mutex);
        g_state.relay_state[id - 1] = (int)d.state;
        pthread_mutex_unlock(&g_state_mutex);
        respond(fd, 200, "OK", "<html>Relay updated. <a href='/'>Back</a></html>");
        return;
    }
    respond(fd, 404, "Not Found", "Not found");
}

int webserver_open_listener(void)
{
    int fd, yes = 1;
    struct sockaddr_in addr = {
        .sin_family = AF_INET, .sin_port = htons(8080),
        .sin_addr.s_addr = htonl(INADDR_ANY)
    };
    fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(fd, 8) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

void *webserver_thread(void *arg)
{
    struct pollfd p = {.fd = g_listen_fd, .events = POLLIN};
    (void)arg;
    while (state_is_running()) {
        int ret = poll(&p, 1, 500);
        if (ret > 0 && (p.revents & POLLIN)) {
            int client = accept4(g_listen_fd, NULL, NULL, SOCK_CLOEXEC);
            if (client >= 0) {
                struct timeval tv = {.tv_sec = 2};
                setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                serve_client(client);
                close(client);
            }
        }
        state_heartbeat(WEBSERVER_THREAD_INDEX);
    }
    return NULL;
}
