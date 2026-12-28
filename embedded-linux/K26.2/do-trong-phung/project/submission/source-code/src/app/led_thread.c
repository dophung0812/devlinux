#define _GNU_SOURCE
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <poll.h>
#include <syslog.h>
#include "system_state.h"
#include "gw_led.h"


static int write_mode(int fd, const char *value, size_t length)
{
    size_t done = 0;
    while (done < length) {
        ssize_t n = write(fd, value + done, length - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd p = { .fd = fd, .events = POLLOUT };
            int ret;
            do { ret = poll(&p, 1, 500); } while (ret < 0 && errno == EINTR);
            if (ret > 0)
                continue;
            errno = ret == 0 ? ETIMEDOUT : errno;
            return -1;
        }
        if (n <= 0)
            return -1;
        done += (size_t)n;
    }
    return 0;
}

void *led_thread(void *arg)
{
    int previous = -1;
    char value[2];
    (void)arg;
    while (state_is_running()) {
        system_snapshot_t s;
        int mode = LED_OFF;
        state_snapshot(&s);
        if (s.wifi_state == WIFI_CONNECTING) mode = LED_BLINK;
        if (s.wifi_state == WIFI_CONNECTED) mode = LED_ON;
        if (mode != previous) {
            int n = snprintf(value, sizeof(value), "%d", mode);
            if (n < 0 || write_mode(g_led_fd, value, (size_t)n) < 0) {
                syslog(LOG_ERR, "Ghi chế độ LED thất bại: %s", strerror(errno));
                previous = -1;
            } else {
                previous = mode;
            }
        }
        state_heartbeat(LED_THREAD_INDEX);
        usleep(100000);
    }
    if (write_mode(g_led_fd, "0", 1) < 0)
        syslog(LOG_WARNING, "Không tắt được LED khi kết thúc: %s", strerror(errno));
    return NULL;
}
