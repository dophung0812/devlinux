#define _GNU_SOURCE
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <syslog.h>
#include "system_state.h"
#include "gw_led.h"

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
            ssize_t written = write(g_led_fd, value, (size_t)n);
            if (written != n) {
                syslog(LOG_ERR, "LED driver write failed: %s", strerror(errno));
                previous = -1;
            } else {
                previous = mode;
            }
        }
        state_heartbeat(LED_THREAD_INDEX);
        usleep(100000);
    }
    if (write(g_led_fd, "0", 1) != 1)
        syslog(LOG_WARNING, "Không tắt được LED khi kết thúc");
    return NULL;
}
