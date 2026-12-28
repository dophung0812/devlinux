#define _GNU_SOURCE
#include <unistd.h>
#include <poll.h>
#include <errno.h>
#include <string.h>
#include <syslog.h>
#include "system_state.h"
#include "gw_btn.h"

void *btn_thread(void *arg)
{
    struct pollfd p = { .fd = g_btn_fd, .events = POLLIN };
    struct gw_btn_event ev;
    (void)arg;

    while (state_is_running()) {
        int ret = poll(&p, 1, 250);
        if (ret > 0 && (p.revents & POLLIN)) {
            ssize_t n;
            do {
                n = read(g_btn_fd, &ev, sizeof(ev));
            } while (n < 0 && errno == EINTR);
            if (n == (ssize_t)sizeof(ev)) {
                if (ev.type == GW_BTN_EVENT_LONG_PRESS) {
                    pthread_mutex_lock(&g_state_mutex);
                    if (g_state.running) {
                        g_state.softap_requested = true;
                        pthread_cond_signal(&g_state_cond);
                    }
                    pthread_mutex_unlock(&g_state_mutex);
                    syslog(LOG_INFO, "Nút Smart Config được giữ ít nhất 5 giây; yêu cầu Soft AP");
                }
            } else if (n == 0) {
                break;
            } else if (n < 0 && errno != EAGAIN) {
                syslog(LOG_ERR, "Đọc sự kiện nút nhấn thất bại: %s", strerror(errno));
                break;
            }
        } else if (ret < 0 && errno != EINTR) {
            syslog(LOG_ERR, "poll nút nhấn thất bại: %s", strerror(errno));
            break;
        } else if (ret > 0 && (p.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            syslog(LOG_ERR, "Thiết bị nút nhấn mất kết nối");
            break;
        }
        state_heartbeat(BTN_THREAD_INDEX);
    }
    return NULL;
}
