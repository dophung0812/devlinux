#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <errno.h>
#include <pthread.h>
#include <syslog.h>
#include <sys/ioctl.h>
#include <time.h>
#include "system_state.h"
#include "display.h"
#include "webserver.h"
#include "gw_relay.h"

void *btn_thread(void *arg);
void *led_thread(void *arg);
void *wifi_manager_thread(void *arg);

static pthread_t thread_id[WORKER_COUNT];
static bool thread_created[WORKER_COUNT];

static void signal_handler(int signo)
{
    (void)signo;
    g_stop_requested = 1;
}

static int open_device(const char *path, int flags)
{
    int fd = open(path, flags | O_CLOEXEC);
    if (fd < 0)
        syslog(LOG_ERR, "open %s: %s", path, strerror(errno));
    return fd;
}

static void request_shutdown(void)
{
    pthread_mutex_lock(&g_state_mutex);
    g_state.running = false;
    g_state.softap_requested = false;
    g_state.wifi_config_pending = false;
    secure_zero(&g_state.request_wifi, sizeof(g_state.request_wifi));
    pthread_cond_broadcast(&g_state_cond);
    pthread_mutex_unlock(&g_state_mutex);
}

static void watchdog_check(void)
{
    struct timespec now;
    int i;
    clock_gettime(CLOCK_MONOTONIC, &now);
    pthread_mutex_lock(&g_state_mutex);
    for (i = 0; i < WORKER_COUNT; i++) {
        time_t age;
        if (!thread_created[i] ||
            (i == DISPLAY_THREAD_INDEX && g_state.display_fault))
            continue;
        age = now.tv_sec - g_state.last_progress[i].tv_sec;
        if (age > 30) {
            syslog(LOG_ERR, "worker %d heartbeat stale (%ld seconds)",
                   i, (long)age);
            g_stop_requested = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_state_mutex);
}

int main(void)
{
    struct sigaction sa;
    pthread_condattr_t cond_attr;
    display_context_t display = {.spi_fd = -1};
    struct timespec now;
    int i, result = EXIT_FAILURE;
    bool cond_initialized = false;

    openlog("devlinux-gateway", LOG_PID | LOG_NDELAY, LOG_DAEMON);
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGTERM, &sa, NULL) < 0 || sigaction(SIGINT, &sa, NULL) < 0) {
        syslog(LOG_ERR, "Không cài được signal handler: %s", strerror(errno));
        goto cleanup;
    }

    i = pthread_condattr_init(&cond_attr);
    if (i != 0) {
        syslog(LOG_ERR, "Không khởi tạo được thuộc tính condition variable: %s", strerror(i));
        goto cleanup;
    }
    i = pthread_condattr_setclock(&cond_attr, CLOCK_MONOTONIC);
    if (i == 0)
        i = pthread_cond_init(&g_state_cond, &cond_attr);
    pthread_condattr_destroy(&cond_attr);
    if (i != 0) {
        syslog(LOG_ERR, "Không khởi tạo được condition variable: %s", strerror(i));
        goto cleanup;
    }
    cond_initialized = true;

    memset(&g_state, 0, sizeof(g_state));
    g_state.running = true;
    g_state.wifi_state = WIFI_DISCONNECTED;
    for (i = 0; i < WORKER_COUNT; i++) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        g_state.last_progress[i] = now;
    }

    g_btn_fd = open_device("/dev/gw_btn", O_RDONLY | O_NONBLOCK);
    g_led_fd = open_device("/dev/gw_led", O_WRONLY);
    g_relay_fd = open_device("/dev/gw_relay", O_RDWR);
    if (g_btn_fd < 0 || g_led_fd < 0 || g_relay_fd < 0)
        goto cleanup;

    for (i = 1; i <= 4; i++) {
        struct relay_ioctl_data d = {.id = (unsigned int)i, .state = GW_RELAY_OFF};
        if (ioctl(g_relay_fd, GW_RELAY_IOC_SET, &d) < 0) {
            syslog(LOG_ERR, "Không thể đưa relay %d về OFF: %s", i, strerror(errno));
            goto cleanup;
        }
    }

    if (display_init(&display) < 0) {
        pthread_mutex_lock(&g_state_mutex);
        g_state.display_fault = true;
        pthread_mutex_unlock(&g_state_mutex);
        syslog(LOG_WARNING, "TFT unavailable; continue without display");
    }

    g_listen_fd = webserver_open_listener();
    if (g_listen_fd < 0) {
        syslog(LOG_ERR, "cannot listen on TCP port 8080");
        goto cleanup_display;
    }

    i = pthread_create(&thread_id[BTN_THREAD_INDEX], NULL, btn_thread, NULL);
    if (i != 0) {
        syslog(LOG_ERR, "Không tạo được luồng nút nhấn: %s", strerror(i));
        goto shutdown;
    }
    thread_created[BTN_THREAD_INDEX] = true;

    i = pthread_create(&thread_id[WIFI_MANAGER_INDEX], NULL, wifi_manager_thread, NULL);
    if (i != 0) {
        syslog(LOG_ERR, "Không tạo được luồng Wi-Fi: %s", strerror(i));
        goto shutdown;
    }
    thread_created[WIFI_MANAGER_INDEX] = true;

    i = pthread_create(&thread_id[LED_THREAD_INDEX], NULL, led_thread, NULL);
    if (i != 0) {
        syslog(LOG_ERR, "Không tạo được luồng LED: %s", strerror(i));
        goto shutdown;
    }
    thread_created[LED_THREAD_INDEX] = true;

    if (display.display_buffer) {
        i = pthread_create(&thread_id[DISPLAY_THREAD_INDEX], NULL,
                           display_thread, &display);
        if (i == 0)
            thread_created[DISPLAY_THREAD_INDEX] = true;
        else {
            pthread_mutex_lock(&g_state_mutex);
            g_state.display_fault = true;
            pthread_mutex_unlock(&g_state_mutex);
            syslog(LOG_WARNING, "Không tạo được luồng màn hình: %s", strerror(i));
        }
    }

    i = pthread_create(&thread_id[WEBSERVER_THREAD_INDEX], NULL,
                       webserver_thread, NULL);
    if (i != 0) {
        syslog(LOG_ERR, "Không tạo được luồng máy chủ web: %s", strerror(i));
        goto shutdown;
    }
    thread_created[WEBSERVER_THREAD_INDEX] = true;

    while (!g_stop_requested) {
        struct timespec delay = {.tv_sec = 5, .tv_nsec = 0};
        int e = clock_nanosleep(CLOCK_MONOTONIC, 0, &delay, NULL);
        if (e != 0 && e != EINTR)
            syslog(LOG_WARNING, "clock_nanosleep: %s", strerror(e));
        if (!g_stop_requested)
            watchdog_check();
    }
    result = EXIT_SUCCESS;

shutdown:
    request_shutdown();
    for (i = 0; i < WORKER_COUNT; i++) {
        if (thread_created[i]) {
            int join_ret = pthread_join(thread_id[i], NULL);
            if (join_ret != 0)
                syslog(LOG_ERR, "Không join được worker %d: %s", i, strerror(join_ret));
        }
    }

cleanup_display:
    display_deinit(&display);
    if (g_listen_fd >= 0) close(g_listen_fd);
cleanup:
    if (g_btn_fd >= 0) close(g_btn_fd);
    if (g_led_fd >= 0) close(g_led_fd);
    if (g_relay_fd >= 0) close(g_relay_fd);
    if (cond_initialized)
        pthread_cond_destroy(&g_state_cond);
    closelog();
    return result;
}
