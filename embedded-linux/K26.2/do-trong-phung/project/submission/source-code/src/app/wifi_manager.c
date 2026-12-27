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
#include "wifi_manager.h"

static int run_cmd(char *const argv[])
{
    pid_t pid = fork();
    int status;
    if (pid < 0) return -1;
    if (pid == 0) { execvp(argv[0], argv); _exit(127); }
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) return -1;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}

static int write_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    size_t len = strlen(text);
    ssize_t n;
    if (fd < 0) return -1;
    n = write(fd, text, len);
    if (n == (ssize_t)len) fsync(fd);
    close(fd);
    return n == (ssize_t)len ? 0 : -1;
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
    } else snprintf(out, size, "unknown");
    if (fd >= 0) close(fd);
}

static int get_ip(char *out, size_t size)
{
    struct ifaddrs *all, *it;
    int result = -1;
    if (getifaddrs(&all) < 0) return -1;
    for (it = all; it; it = it->ifa_next) {
        if (it->ifa_addr && !strcmp(it->ifa_name, "wlan0") &&
            it->ifa_addr->sa_family == AF_INET) {
            struct sockaddr_in *a = (struct sockaddr_in *)it->ifa_addr;
            if (inet_ntop(AF_INET, &a->sin_addr, out, size)) result = 0;
            break;
        }
    }
    freeifaddrs(all);
    return result;
}

static int start_softap(void)
{
    char id[20], ssid[64], hostapd[512], dns[256];
    char *stop_sta[] = {"systemctl", "stop", "wpa_supplicant@wlan0", NULL};
    char *flush[] = {"ip", "addr", "flush", "dev", "wlan0", NULL};
    char *addr[] = {"ip", "addr", "add", "192.168.4.1/24", "dev", "wlan0", NULL};
    char *up[] = {"ip", "link", "set", "wlan0", "up", NULL};
    char *ap[] = {"systemctl", "restart", "hostapd", NULL};
    char *dhcp[] = {"systemctl", "restart", "dnsmasq", NULL};

    device_id(id, sizeof(id));
    snprintf(ssid, sizeof(ssid), "DevLinux_GW_%s", id);
    snprintf(hostapd, sizeof(hostapd),
             "interface=wlan0\ndriver=nl80211\nssid=%s\nhw_mode=g\nchannel=6\n"
             "auth_algs=1\nwpa=0\n", ssid);
    snprintf(dns, sizeof(dns),
             "interface=wlan0\nbind-interfaces\ndhcp-range=192.168.4.2,"
             "192.168.4.20,255.255.255.0,24h\n");

    run_cmd(stop_sta);
    run_cmd(flush);
    if (run_cmd(addr) || run_cmd(up)) return -1;
    if (write_file("/etc/hostapd/hostapd.conf", hostapd) ||
        write_file("/etc/dnsmasq.d/devlinux-gateway.conf", dns)) return -1;
    if (run_cmd(ap) || run_cmd(dhcp)) return -1;

    pthread_mutex_lock(&g_state_mutex);
    snprintf(g_state.ap_ssid, sizeof(g_state.ap_ssid), "%.32s", ssid);
    g_state.ssid[0] = '\0';
    g_state.ip[0] = '\0';
    pthread_mutex_unlock(&g_state_mutex);
    state_set_wifi(WIFI_SOFT_AP);
    return 0;
}

static int quote_wpa_value(const char *input, char *output, size_t capacity)
{
    size_t used = 0;
    while (*input) {
        unsigned char ch = (unsigned char)*input++;
        if (ch == '\n' || ch == '\r')
            return -1;
        if (ch == '"' || ch == '\\') {
            if (used + 1 >= capacity) return -1;
            output[used++] = '\\';
        }
        if (used + 1 >= capacity) return -1;
        output[used++] = (char)ch;
    }
    output[used] = '\0';
    return 0;
}

static int start_station(const wifi_request_t *cfg)
{
    char conf[512], escaped_ssid[80], escaped_password[140], ip[16] = {0};
    char *stop_ap[] = {"systemctl", "stop", "hostapd", NULL};
    char *stop_dns[] = {"systemctl", "stop", "dnsmasq", NULL};
    char *flush[] = {"ip", "addr", "flush", "dev", "wlan0", NULL};
    char *sta[] = {"systemctl", "restart", "wpa_supplicant@wlan0", NULL};
    char *dhcp[] = {"udhcpc", "-i", "wlan0", "-n", "-q", "-t", "5", "-T", "3", NULL};
    int i;

    state_set_wifi(WIFI_CONNECTING);
    run_cmd(stop_ap);
    run_cmd(stop_dns);
    run_cmd(flush);

    if (quote_wpa_value(cfg->ssid, escaped_ssid, sizeof(escaped_ssid)) < 0 ||
        quote_wpa_value(cfg->password, escaped_password, sizeof(escaped_password)) < 0)
        return -1;

    snprintf(conf, sizeof(conf),
             "ctrl_interface=DIR=/run/wpa_supplicant GROUP=netdev\n"
             "update_config=1\ncountry=VN\nnetwork={\n ssid=\"%s\"\n psk=\"%s\"\n}\n",
             escaped_ssid, escaped_password);
    if (write_file("/etc/wpa_supplicant/wpa_supplicant-wlan0.conf", conf) < 0) {
        secure_zero(conf, sizeof(conf));
        return -1;
    }
    secure_zero(conf, sizeof(conf));
    secure_zero(escaped_password, sizeof(escaped_password));

    if (run_cmd(sta) < 0) return -1;
    run_cmd(dhcp);

    for (i = 0; i < 20 && state_is_running(); i++) {
        if (get_ip(ip, sizeof(ip)) == 0 && strcmp(ip, "0.0.0.0") != 0)
            break;
        sleep(1);
        state_heartbeat(WIFI_MANAGER_INDEX);
    }
    if (!ip[0]) return -1;

    pthread_mutex_lock(&g_state_mutex);
    snprintf(g_state.ssid, sizeof(g_state.ssid), "%.32s", cfg->ssid);
    snprintf(g_state.ip, sizeof(g_state.ip), "%s", ip);
    pthread_mutex_unlock(&g_state_mutex);
    state_set_wifi(WIFI_CONNECTED);
    return 0;
}

void *wifi_manager_thread(void *arg)
{
    wifi_request_t boot = {0};
    (void)arg;
    if (wifi_config_load(&boot) == 0) {
        if (start_station(&boot) < 0) start_softap();
    } else start_softap();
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
            if (start_softap() < 0) state_set_wifi(WIFI_DISCONNECTED);
        } else if (want_config) {
            if (wifi_config_save(&req) < 0 || start_station(&req) < 0) {
                state_set_wifi(WIFI_DISCONNECTED);
                start_softap();
            }
            secure_zero(&req, sizeof(req));
        }
    }
    return NULL;
}
