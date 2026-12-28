#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <signal.h>
#include <poll.h>
#include <syslog.h>
#include "wifi_manager.h"

#define WIFI_CONNECT_TIMEOUT 20

static int run_cmd(char *const argv[])
{
    pid_t pid = fork();
    int status;
    if (pid < 0)
        return -1;
    if (pid == 0) {
        execvp(argv[0], argv);
        _exit(127);
    }
    for (;;) {
        pid_t w = waitpid(pid, &status, 0);
        if (w == pid)
            break;
        if (w < 0 && errno == EINTR)
            continue;
        return -1;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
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
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    int ret;
    if (fd < 0)
        return -1;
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
            if (inet_ntop(AF_INET, &a->sin_addr, out, size))
                result = 0;
            break;
        }
    }
    freeifaddrs(all);
    return result;
}

static int service_active(const char *service)
{
    char *argv[] = {"systemctl", "is-active", "--quiet", (char *)service, NULL};
    return run_cmd(argv) == 0;
}

static int stop_service(const char *service)
{
    char *stop[] = {"systemctl", "stop", (char *)service, NULL};
    char *active[] = {"systemctl", "is-active", "--quiet", (char *)service, NULL};
    if (run_cmd(stop) < 0) {
        /* Service inactive cũng được xem là đã dừng nếu is-active trả khác 0. */
        if (run_cmd(active) == 0) {
            syslog(LOG_ERR, "Không dừng được dịch vụ %s", service);
            return -1;
        }
    }
    if (run_cmd(active) == 0) {
        syslog(LOG_ERR, "Dịch vụ %s vẫn đang chạy sau khi dừng", service);
        return -1;
    }
    return 0;
}

static void cleanup_ap(void)
{
    char *stop_hostapd[] = {"systemctl", "stop", "hostapd", NULL};
    char *stop_dnsmasq[] = {"systemctl", "stop", "dnsmasq", NULL};
    run_cmd(stop_dnsmasq);
    run_cmd(stop_hostapd);
}

static void cleanup_station(void)
{
    char *stop_sta[] = {"systemctl", "stop", "wpa_supplicant@wlan0", NULL};
    char *flush[] = {"ip", "addr", "flush", "dev", "wlan0", NULL};
    run_cmd(stop_sta);
    run_cmd(flush);
}

static int start_softap(void)
{
    char id[20], ssid[64], hostapd[512], dns[256];
    char *flush[] = {"ip", "addr", "flush", "dev", "wlan0", NULL};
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
    if (run_cmd(flush) < 0 || run_cmd(addr) < 0 || run_cmd(up) < 0 ||
        write_file("/etc/hostapd/hostapd.conf", hostapd) < 0 ||
        write_file("/etc/dnsmasq.d/devlinux-gateway.conf", dns) < 0)
        goto rollback;

    if (run_cmd(ap) < 0 || !service_active("hostapd"))
        goto rollback;
    if (run_cmd(dhcp) < 0 || !service_active("dnsmasq"))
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

static int wpa_completed(void)
{
    FILE *fp = popen("wpa_cli -i wlan0 status 2>/dev/null", "r");
    char line[256];
    int completed = 0;
    if (!fp)
        return 0;
    while (fgets(line, sizeof(line), fp)) {
        if (!strncmp(line, "wpa_state=COMPLETED", 19)) {
            completed = 1;
            break;
        }
    }
    pclose(fp);
    return completed;
}

static int start_station(const wifi_request_t *cfg)
{
    char conf[512], escaped_ssid[80], escaped_password[140], ip[16] = {0};
    char *flush[] = {"ip", "addr", "flush", "dev", "wlan0", NULL};
    char *sta[] = {"systemctl", "restart", "wpa_supplicant@wlan0", NULL};
    char *dhcp[] = {"udhcpc", "-i", "wlan0", "-n", "-q", "-t", "5", "-T", "3", NULL};
    int i;

    state_set_wifi(WIFI_CONNECTING);
    if (stop_service("hostapd") < 0 || stop_service("dnsmasq") < 0)
        return -1;
    if (run_cmd(flush) < 0)
        return -1;

    if (quote_wpa_value(cfg->ssid, escaped_ssid, sizeof(escaped_ssid)) < 0 ||
        quote_wpa_value(cfg->password, escaped_password, sizeof(escaped_password)) < 0)
        return -1;

    snprintf(conf, sizeof(conf),
             "ctrl_interface=DIR=/run/wpa_supplicant GROUP=netdev\n"
             "update_config=1\ncountry=VN\nnetwork={\n ssid=\"%s\"\n psk=\"%s\"\n}\n",
             escaped_ssid, escaped_password);
    if (write_file("/etc/wpa_supplicant/wpa_supplicant-wlan0.conf", conf) < 0) {
        secure_zero(conf, sizeof(conf));
        secure_zero(escaped_password, sizeof(escaped_password));
        return -1;
    }
    secure_zero(conf, sizeof(conf));
    secure_zero(escaped_password, sizeof(escaped_password));
    secure_zero(escaped_ssid, sizeof(escaped_ssid));

    if (run_cmd(sta) < 0 || !service_active("wpa_supplicant@wlan0"))
        goto fail;

    /* Xác nhận xác thực WPA trước khi chạy DHCP. */
    for (i = 0; i < WIFI_CONNECT_TIMEOUT && state_is_running(); i++) {
        if (wpa_completed())
            break;
        sleep(1);
        state_heartbeat(WIFI_MANAGER_INDEX);
    }
    if (i >= WIFI_CONNECT_TIMEOUT || !state_is_running())
        goto fail;

    if (run_cmd(dhcp) < 0)
        goto fail;
    for (i = 0; i < 5 && state_is_running(); i++) {
        if (get_ip(ip, sizeof(ip)) == 0 && strcmp(ip, "0.0.0.0") != 0)
            break;
        sleep(1);
        state_heartbeat(WIFI_MANAGER_INDEX);
    }
    if (!ip[0] || i >= 5)
        goto fail;

    pthread_mutex_lock(&g_state_mutex);
    snprintf(g_state.ssid, sizeof(g_state.ssid), "%.32s", cfg->ssid);
    snprintf(g_state.ip, sizeof(g_state.ip), "%s", ip);
    pthread_mutex_unlock(&g_state_mutex);
    state_set_wifi(WIFI_CONNECTED);
    return 0;

fail:
    syslog(LOG_ERR, "Kết nối Station thất bại; dừng dịch vụ trước khi quay lại Soft AP");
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
