#define _GNU_SOURCE
#include <unistd.h>
#include <poll.h>
#include <errno.h>
#include "system_state.h"
#include "gw_btn.h"

void *btn_thread(void *arg)
{
    struct pollfd p = {.fd = g_btn_fd, .events = POLLIN};
    struct gw_btn_event ev;
    unsigned long long pressed_at = 0;
    (void)arg;

    while (state_is_running()) {
        int ret = poll(&p, 1, 250);
        if (ret > 0 && (p.revents & POLLIN)) {
            ssize_t n = read(g_btn_fd, &ev, sizeof(ev));
            if (n == sizeof(ev)) {
                if (ev.type == GW_BTN_EVENT_PRESS) {
                    pressed_at = ev.timestamp_ns;
                } else if (ev.type == GW_BTN_EVENT_RELEASE && pressed_at) {
                    if (ev.timestamp_ns >= pressed_at &&
                        ev.timestamp_ns - pressed_at >= 5000000000ULL) {
                        pthread_mutex_lock(&g_state_mutex);
                        g_state.softap_requested = true;
                        pthread_cond_signal(&g_state_cond);
                        pthread_mutex_unlock(&g_state_mutex);
                    }
                    pressed_at = 0;
                }
            }
        } else if (ret < 0 && errno != EINTR) {
            break;
        }
        state_heartbeat(BTN_THREAD_INDEX);
    }
    return NULL;
}
