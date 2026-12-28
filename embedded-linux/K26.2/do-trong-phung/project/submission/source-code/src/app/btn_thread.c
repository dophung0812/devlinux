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
    int is_pressed = 0;
    (void)arg;

    while (state_is_running()) {
        int ret = poll(&p, 1, 250);
        if (ret > 0 && (p.revents & POLLIN)) {
            ssize_t n = read(g_btn_fd, &ev, sizeof(ev));
            if (n == sizeof(ev)) {
                if (ev.type == GW_BTN_EVENT_PRESS && !is_pressed) {
                    pressed_at = ev.timestamp_ns;
                    is_pressed = 1;
                } else if (ev.type == GW_BTN_EVENT_RELEASE && is_pressed) {
                    unsigned long long duration = 0;
                    if (ev.timestamp_ns >= pressed_at)
                        duration = ev.timestamp_ns - pressed_at;

                    if (duration >= 5000000000ULL &&
                        duration <= 60000000000ULL) {
                        pthread_mutex_lock(&g_state_mutex);
                        g_state.softap_requested = true;
                        pthread_cond_signal(&g_state_cond);
                        pthread_mutex_unlock(&g_state_mutex);
                    }
                    pressed_at = 0;
                    is_pressed = 0;
                } else {
                    /* Bỏ qua cạnh lặp hoặc sai thứ tự, không đặt lại mốc nhấn. */
                }
            } else if (n < 0 && errno != EAGAIN && errno != EINTR) {
                break;
            }
        } else if (ret < 0 && errno != EINTR) {
            break;
        } else if (ret > 0 && (p.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            break;
        }
        state_heartbeat(BTN_THREAD_INDEX);
    }
    return NULL;
}
