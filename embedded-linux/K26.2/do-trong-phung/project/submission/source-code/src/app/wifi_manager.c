#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <signal.h>
#include <poll.h>
#include <time.h>
#include <limits.h>
#include <syslog.h>
#include "wifi_manager.h"

#define WIFI_CONNECT_TIMEOUT 20

static int run_cmd_timeout(char *const argv[], int timeout_ms)
{
    pid_t pid;
    int status = 0, elapsed = 0;

    pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        int nullfd = open("/dev/null", O_WRONLY);
        if (nullfd >= 0) {
            (void)dup2(nullfd, STDOUT_FILENO);
            (void)dup2(nullfd, STDERR_FILENO);
            close(nullfd);
        }
        execvp(argv[0], argv);
        _exit(127);
    }

    while (elapsed < timeout_ms) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
                return 0;
            errno = EIO;
            return -1;
        }
        if (w < 0 && errno != EINTR)
            return -1;
        {
            struct timespec delay = { .tv_sec = 0, .tv_nsec = 100000000L };
            while (nanosleep(&delay, &delay) < 0 && errno == EINTR) { }
        }
        elapsed += 100;
    }

    if (kill(pid, SIGTERM) < 0 && errno != ESRCH)
        syslog(LOG_WARNING, "Không gửi được SIGTERM cho tiến trình %ld: %s",
               (long)pid, strerror(errno));
    for (elapsed = 0; elapsed < 500; elapsed += 50) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            errno = ETIMEDOUT;
            return -1;
        }
        if (w < 0 && errno != EINTR)
            break;
        {
            struct timespec delay = { .tv_sec = 0, .tv_nsec = 50000000L };
            while (nanosleep(&delay, &delay) < 0 && errno == EINTR) { }
        }
    }
    if (kill(pid, SIGKILL) < 0 && errno != ESRCH)
        syslog(LOG_WARNING, "Không gửi được SIGKILL cho tiến trình %ld: %s",
               (long)pid, strerror(errno));
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) { }
    errno = ETIMEDOUT;
    return -1;
}

static int run_cmd(char *const argv[])
{
    int ret = run_cmd_timeout(argv, 5000);
    if (ret < 0)
        syslog(LOG_ERR, "Lệnh %s thất bại hoặc vượt thời hạn: %s",
               argv[0], strerror(errno));
    return ret;
}

static int run_capture(char *const argv[], char *output, size_t capacity,
                       int timeout_ms)
{
    int pipefd[2] = {-1, -1};
    pid_t pid;
    size_t used = 0;
    int status = 0, elapsed = 0, eof = 0, child_done = 0;

    if (!output || capacity < 2) {
        errno = EINVAL;
        return -1;
    }
    output[0] = '\0';
    if (pipe2(pipefd, O_CLOEXEC | O_NONBLOCK) < 0)
        return -1;
    pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pipefd[0]);
        if (dup2(pipefd[1], STDOUT_FILENO) < 0)
            _exit(126);
        close(pipefd[1]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(pipefd[1]);
    pipefd[1] = -1;

    while (elapsed < timeout_ms && (!eof || !child_done)) {
        struct pollfd pfd = { .fd = pipefd[0], .events = POLLIN | POLLHUP };
        int pr = poll(&pfd, 1, 100);
        if (pr < 0 && errno != EINTR)
            break;
        if (pr > 0 && (pfd.revents & (POLLIN | POLLHUP))) {
            for (;;) {
                char chunk[128];
                ssize_t n = read(pipefd[0], chunk, sizeof(chunk));
                if (n > 0) {
                    size_t copy = (size_t)n;
                    if (copy > capacity - 1 - used)
                        copy = capacity - 1 - used;
                    if (copy) {
                        memcpy(output + used, chunk, copy);
                        used += copy;
                        output[used] = '\0';
                    }
                    continue;
                }
                if (n == 0) eof = 1;
                if (n < 0 && errno != EAGAIN && errno != EINTR)
                    eof = 1;
                break;
            }
        }
        if (!child_done) {
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid)
                child_done = 1;
            else if (w < 0 && errno != EINTR)
                break;
        }
        elapsed += 100;
    }

    if (!child_done) {
        (void)kill(pid, SIGTERM);
        for (elapsed = 0; elapsed < 300; elapsed += 50) {
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid) { child_done = 1; break; }
            if (w < 0 && errno != EINTR) break;
            {
                struct timespec delay = { .tv_sec = 0, .tv_nsec = 50000000L };
                while (nanosleep(&delay, &delay) < 0 && errno == EINTR) { }
            }
        }
    }
    if (!child_done) {
        (void)kill(pid, SIGKILL);
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) { }
    }
    if (pipefd[0] >= 0)
        close(pipefd[0]);
    output[used] = '\0';
    if (!child_done || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        errno = child_done ? EIO : ETIMEDOUT;
        return -1;
    }
    return 0;
}

static int write_full(int fd, const char *text, size_t len)
{
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, text + done, len - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        done += (size_t)n;
    }
    return 0;
}

static int write_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    int ret;
    if (fd < 0)
        return -1;
    if (fchmod(fd, 0600) < 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    ret = write_full(fd, text, strlen(text));
    if (ret == 0 && fsync(fd) < 0)
        ret = -1;
    if (close(fd) < 0)
        ret = -1;
    return ret;
}

static void device_id(char *out, size_t size)
{
    struct ifreq ifr;
    unsigned char *m;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, "wlan0", IFNAMSIZ - 1);
    if (fd >= 0 && ioctl(fd, SIOCGIFHWADDR, &ifr) == 0) {
        m = (unsigned char *)ifr.ifr_hwaddr.sa_data;
        snprintf(out, size, "%02x%02x%02x%02x", m[2], m[3], m[4], m[5]);
    } else {
        snprintf(out, size, "unknown");
    }
    if (fd >= 0)
        close(fd);
}

static int get_ip(char *out, size_t size)
{
    struct ifaddrs *all, *it;
    int result = -1;
    if (getifaddrs(&all) < 0)
        return -1;
    for (it = all; it; it = it->ifa_next) {
        if (it->ifa_addr && !strcmp(it->ifa_name, "wlan0") &&
            it->ifa_addr->sa_family == AF_INET) {
            struct sockaddr_in *a = (struct sockaddr_in *)it->ifa_addr;
            uint32_t host = ntohl(a->sin_addr.s_addr);
            if (host != INADDR_ANY && host != INADDR_LOOPBACK &&
                (host & 0xffff0000U) != 0xa9fe0000U &&
                (host & 0xf0000000U) != 0xe0000000U &&
                inet_ntop(AF_INET, &a->sin_addr, out, size))
                result = 0;
            if (result == 0)
                break;
        }
    }
    freeifaddrs(all);
    return result;
}

static int deadline_remaining_ms(const struct timespec *deadline);

static int service_active_timeout(const char *service, int timeout_ms)
{
    char output[64];
    char *argv[] = { "systemctl", "show", "--property=ActiveState", "--value",
                     (char *)service, NULL };
    size_t len;
    if (run_capture(argv, output, sizeof(output), timeout_ms) < 0)
        return -1;
    len = strcspn(output, "\r\n");
    output[len] = '\0';
    if (!strcmp(output, "active"))
        return 1;
    if (!strcmp(output, "inactive") || !strcmp(output, "failed"))
        return 0;
    if (!strcmp(output, "deactivating") || !strcmp(output, "activating"))
        return 2;
    errno = EPROTO;
    return -1;
}

static int service_active(const char *service)
{
    return service_active_timeout(service, 500);
}

static int stop_service(const char *service)
{
    char *stop[] = { "systemctl", "stop", (char *)service, NULL };
    struct timespec deadline, delay = { .tv_sec = 0, .tv_nsec = 100000000L };
    int active, remaining;

    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += 2;
    active = service_active_timeout(service, 300);
    if (active < 0) {
        syslog(LOG_ERR, "Không xác định được trạng thái dịch vụ %s: %s",
               service, strerror(errno));
        return -1;
    }
    if (active == 0)
        return 0;

    remaining = deadline_remaining_ms(&deadline);
    if (remaining > 0)
        (void)run_cmd_timeout(stop, remaining < 1500 ? remaining : 1500);
    while ((remaining = deadline_remaining_ms(&deadline)) > 0) {
        active = service_active_timeout(service, remaining < 300 ? remaining : 300);
        if (active == 0)
            return 0;
        if (active < 0)
            return -1;
        while (nanosleep(&delay, &delay) < 0 && errno == EINTR) { }
        delay.tv_sec = 0;
        delay.tv_nsec = 100000000L;
    }
    syslog(LOG_ERR, "Dịch vụ %s vẫn active sau timeout dừng 2 giây", service);
    errno = ETIMEDOUT;
    return -1;
}

static void cleanup_ap(void)
{
    char *stop_hostapd[] = {"systemctl", "stop", "hostapd", NULL};
    char *stop_dnsmasq[] = {"systemctl", "stop", "dnsmasq", NULL};
    if (run_cmd_timeout(stop_dnsmasq, 2000) < 0)
        syslog(LOG_WARNING, "Không dừng được dnsmasq trong thời hạn cleanup: %s", strerror(errno));
    if (run_cmd_timeout(stop_hostapd, 2000) < 0)
        syslog(LOG_WARNING, "Không dừng được hostapd trong thời hạn cleanup: %s", strerror(errno));
}

static void cleanup_station(void)
{
    char *stop_sta[] = {"systemctl", "stop", "wpa_supplicant@wlan0", NULL};
    char *flush[] = {"ip", "addr", "flush", "dev", "wlan0", NULL};
    char *flush_routes[] = {"ip", "route", "flush", "dev", "wlan0", NULL};
    if (run_cmd_timeout(stop_sta, 2000) < 0)
        syslog(LOG_WARNING, "Không dừng được wpa_supplicant trong thời hạn cleanup: %s", strerror(errno));
    if (run_cmd_timeout(flush, 2000) < 0)
        syslog(LOG_WARNING, "Không xóa được địa chỉ wlan0 trong thời hạn cleanup: %s", strerror(errno));
    if (run_cmd_timeout(flush_routes, 2000) < 0)
        syslog(LOG_WARNING, "Không xóa được route wlan0 trong thời hạn cleanup: %s", strerror(errno));
}

static int start_softap(void)
{
    char id[20], ssid[64], hostapd[512], dns[256];
    char *flush[] = {"ip", "addr", "flush", "dev", "wlan0", NULL};
    char *flush_routes[] = {"ip", "route", "flush", "dev", "wlan0", NULL};
    char *addr[] = {"ip", "addr", "add", "192.168.4.1/24", "dev", "wlan0", NULL};
    char *up[] = {"ip", "link", "set", "wlan0", "up", NULL};
    char *ap[] = {"systemctl", "restart", "hostapd", NULL};
    char *dhcp[] = {"systemctl", "restart", "dnsmasq", NULL};

    state_set_wifi(WIFI_DISCONNECTED);
    if (stop_service("wpa_supplicant@wlan0") < 0)
        return -1;

    device_id(id, sizeof(id));
    snprintf(ssid, sizeof(ssid), "DevLinux_GW_%s", id);
    snprintf(hostapd, sizeof(hostapd),
             "interface=wlan0\ndriver=nl80211\nssid=%s\nhw_mode=g\nchannel=6\n"
             "auth_algs=1\nwpa=0\n", ssid);
    snprintf(dns, sizeof(dns),
             "interface=wlan0\nbind-interfaces\ndhcp-range=192.168.4.2,"
             "192.168.4.20,255.255.255.0,24h\n");

    cleanup_ap();
    if (run_cmd(flush) < 0 || run_cmd(flush_routes) < 0 ||
        run_cmd(addr) < 0 || run_cmd(up) < 0 ||
        write_file("/etc/hostapd/hostapd.conf", hostapd) < 0 ||
        write_file("/etc/dnsmasq.d/devlinux-gateway.conf", dns) < 0)
        goto rollback;

    if (run_cmd_timeout(ap, 10000) < 0 || service_active("hostapd") != 1)
        goto rollback;
    if (run_cmd_timeout(dhcp, 10000) < 0 || service_active("dnsmasq") != 1)
        goto rollback;

    pthread_mutex_lock(&g_state_mutex);
    snprintf(g_state.ap_ssid, sizeof(g_state.ap_ssid), "%.32s", ssid);
    g_state.ssid[0] = '\0';
    g_state.ip[0] = '\0';
    pthread_mutex_unlock(&g_state_mutex);
    state_set_wifi(WIFI_SOFT_AP);
    return 0;

rollback:
    syslog(LOG_ERR, "Không khởi động được Soft AP; thu hồi dịch vụ đã bật");
    cleanup_ap();
    run_cmd(flush);
    run_cmd(flush_routes);
    state_set_wifi(WIFI_DISCONNECTED);
    return -1;
}

static int quote_wpa_value(const char *input, char *output, size_t capacity)
{
    size_t used = 0;
    while (*input) {
        unsigned char ch = (unsigned char)*input++;
        if (ch == '\n' || ch == '\r')
            return -1;
        if (ch == '"' || ch == '\\') {
            if (used + 1 >= capacity)
                return -1;
            output[used++] = '\\';
        }
        if (used + 1 >= capacity)
            return -1;
        output[used++] = (char)ch;
    }
    output[used] = '\0';
    return 0;
}

static int deadline_remaining_ms(const struct timespec *deadline)
{
    struct timespec now;
    long long remaining;
    clock_gettime(CLOCK_MONOTONIC, &now);
    remaining = (long long)(deadline->tv_sec - now.tv_sec) * 1000LL +
                (deadline->tv_nsec - now.tv_nsec) / 1000000LL;
    if (remaining <= 0)
        return 0;
    return remaining > INT_MAX ? INT_MAX : (int)remaining;
}

static int wpa_completed(int timeout_ms)
{
    char output[1024];
    char *argv[] = { "wpa_cli", "-i", "wlan0", "status", NULL };
    char *line, *save = NULL;
    int ret;

    ret = run_capture(argv, output, sizeof(output), timeout_ms);
    if (ret < 0) {
        syslog(LOG_DEBUG, "Chưa lấy được trạng thái wpa_supplicant: %s",
               strerror(errno));
        secure_zero(output, sizeof(output));
        return 0;
    }
    for (line = strtok_r(output, "\r\n", &save); line;
         line = strtok_r(NULL, "\r\n", &save)) {
        if (!strcmp(line, "wpa_state=COMPLETED")) {
            secure_zero(output, sizeof(output));
            return 1;
        }
    }
    secure_zero(output, sizeof(output));
    return 0;
}

static int start_station(const wifi_request_t *cfg)
{
    char conf[512], escaped_ssid[80], escaped_password[140], ip[16] = {0};
    char *flush[] = { "ip", "addr", "flush", "dev", "wlan0", NULL };
    char *flush_routes[] = { "ip", "route", "flush", "dev", "wlan0", NULL };
    char *sta[] = { "systemctl", "restart", "wpa_supplicant@wlan0", NULL };
    char *dhcp[] = { "udhcpc", "-i", "wlan0", "-n", "-q", "-t", "5", "-T", "3", NULL };
    struct timespec deadline, delay = { .tv_sec = 0, .tv_nsec = 250000000L };
    int remaining;

    state_set_wifi(WIFI_CONNECTING);
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += WIFI_CONNECT_TIMEOUT;
    if (stop_service("hostapd") < 0 || stop_service("dnsmasq") < 0)
        return -1;
    if (run_cmd(flush) < 0 || run_cmd(flush_routes) < 0)
        return -1;

    if (quote_wpa_value(cfg->ssid, escaped_ssid, sizeof(escaped_ssid)) < 0 ||
        quote_wpa_value(cfg->password, escaped_password, sizeof(escaped_password)) < 0)
        return -1;

    if (!cfg->password[0]) {
        snprintf(conf, sizeof(conf),
                 "ctrl_interface=DIR=/run/wpa_supplicant GROUP=netdev\n"
                 "update_config=1\ncountry=VN\nnetwork={\n ssid=\"%s\"\n key_mgmt=NONE\n}\n",
                 escaped_ssid);
    } else if (strlen(cfg->password) == 64) {
        snprintf(conf, sizeof(conf),
                 "ctrl_interface=DIR=/run/wpa_supplicant GROUP=netdev\n"
                 "update_config=1\ncountry=VN\nnetwork={\n ssid=\"%s\"\n psk=%s\n}\n",
                 escaped_ssid, cfg->password);
    } else {
        snprintf(conf, sizeof(conf),
                 "ctrl_interface=DIR=/run/wpa_supplicant GROUP=netdev\n"
                 "update_config=1\ncountry=VN\nnetwork={\n ssid=\"%s\"\n psk=\"%s\"\n}\n",
                 escaped_ssid, escaped_password);
    }
    if (write_file("/etc/wpa_supplicant/wpa_supplicant-wlan0.conf", conf) < 0) {
        secure_zero(conf, sizeof(conf));
        secure_zero(escaped_password, sizeof(escaped_password));
        secure_zero(escaped_ssid, sizeof(escaped_ssid));
        return -1;
    }
    secure_zero(conf, sizeof(conf));
    secure_zero(escaped_password, sizeof(escaped_password));
    secure_zero(escaped_ssid, sizeof(escaped_ssid));

    remaining = deadline_remaining_ms(&deadline);
    if (remaining <= 0 || run_cmd_timeout(sta, remaining < 10000 ? remaining : 10000) < 0 ||
        service_active("wpa_supplicant@wlan0") != 1)
        goto fail;

    /* Xác nhận WPA và DHCP trong cùng deadline 20 giây, không cộng dồn timeout. */
    for (;;) {
        remaining = deadline_remaining_ms(&deadline);
        if (remaining <= 0 || !state_is_running())
            goto fail;
        if (wpa_completed(remaining < 500 ? remaining : 500))
            break;
        if (remaining <= 250)
            goto fail;
        while (nanosleep(&delay, &delay) < 0 && errno == EINTR) { }
        delay.tv_sec = 0;
        delay.tv_nsec = 250000000L;
        state_heartbeat(WIFI_MANAGER_INDEX);
    }

    remaining = deadline_remaining_ms(&deadline);
    if (remaining <= 0 || run_cmd_timeout(dhcp, remaining) < 0)
        goto fail;
    for (;;) {
        remaining = deadline_remaining_ms(&deadline);
        if (remaining <= 0 || !state_is_running())
            goto fail;
        if (get_ip(ip, sizeof(ip)) == 0)
            break;
        delay.tv_sec = 0;
        delay.tv_nsec = 250000000L;
        while (nanosleep(&delay, &delay) < 0 && errno == EINTR) { }
        delay.tv_sec = 0;
        delay.tv_nsec = 250000000L;
        state_heartbeat(WIFI_MANAGER_INDEX);
    }

    pthread_mutex_lock(&g_state_mutex);
    snprintf(g_state.ssid, sizeof(g_state.ssid), "%.32s", cfg->ssid);
    snprintf(g_state.ip, sizeof(g_state.ip), "%s", ip);
    pthread_mutex_unlock(&g_state_mutex);
    state_set_wifi(WIFI_CONNECTED);
    return 0;

fail:
    syslog(LOG_ERR, "Kết nối Station thất bại hoặc vượt deadline 20 giây; dừng dịch vụ trước khi quay lại Soft AP");
    cleanup_station();
    return -1;
}

void *wifi_manager_thread(void *arg)
{
    wifi_request_t boot = {0};
    (void)arg;
    if (wifi_config_load(&boot) == 0) {
        if (start_station(&boot) < 0 && start_softap() < 0)
            state_set_wifi(WIFI_DISCONNECTED);
    } else if (start_softap() < 0) {
        state_set_wifi(WIFI_DISCONNECTED);
    }
    secure_zero(&boot, sizeof(boot));

    while (state_is_running()) {
        wifi_request_t req = {0};
        int want_ap, want_config = 0;
        pthread_mutex_lock(&g_state_mutex);
        while (g_state.running && !g_state.softap_requested &&
               !g_state.wifi_config_pending) {
            struct timespec until;
            clock_gettime(CLOCK_MONOTONIC, &until);
            until.tv_sec += 5;
            pthread_cond_timedwait(&g_state_cond, &g_state_mutex, &until);
            clock_gettime(CLOCK_MONOTONIC,
                          &g_state.last_progress[WIFI_MANAGER_INDEX]);
        }
        if (!g_state.running) {
            pthread_mutex_unlock(&g_state_mutex);
            break;
        }
        want_ap = g_state.softap_requested;
        g_state.softap_requested = false;
        if (!want_ap && g_state.wifi_config_pending) {
            req = g_state.request_wifi;
            secure_zero(&g_state.request_wifi, sizeof(g_state.request_wifi));
            g_state.wifi_config_pending = false;
            want_config = 1;
        }
        pthread_mutex_unlock(&g_state_mutex);

        if (want_ap) {
            if (start_softap() < 0)
                state_set_wifi(WIFI_DISCONNECTED);
        } else if (want_config) {
            if (wifi_config_save(&req) < 0 || start_station(&req) < 0) {
                state_set_wifi(WIFI_DISCONNECTED);
                if (start_softap() < 0)
                    state_set_wifi(WIFI_DISCONNECTED);
            }
            secure_zero(&req, sizeof(req));
        }
    }
    cleanup_ap();
    cleanup_station();
    return NULL;
}
