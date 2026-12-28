#define _GNU_SOURCE
#include <string.h>
#include <time.h>
#include <pthread.h>
#include "system_state.h"

system_state_t g_state;
pthread_mutex_t g_state_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t g_relay_fd_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t g_state_cond;
volatile sig_atomic_t g_stop_requested = 0;
int g_btn_fd = -1, g_led_fd = -1, g_relay_fd = -1, g_listen_fd = -1;

void secure_zero(void *ptr, size_t len)
{
    volatile unsigned char *p = ptr;
    while (len--) *p++ = 0;
}

int state_is_running(void)
{
    int running;
    pthread_mutex_lock(&g_state_mutex);
    running = g_state.running;
    pthread_mutex_unlock(&g_state_mutex);
    return running;
}

void state_heartbeat(int index)
{
    if (index < 0 || index >= WORKER_COUNT) return;
    pthread_mutex_lock(&g_state_mutex);
    clock_gettime(CLOCK_MONOTONIC, &g_state.last_progress[index]);
    pthread_mutex_unlock(&g_state_mutex);
}

void state_set_wifi(wifi_state_t state)
{
    pthread_mutex_lock(&g_state_mutex);
    g_state.wifi_state = state;
    if (state != WIFI_CONNECTED) {
        g_state.ssid[0] = '\0';
        g_state.ip[0] = '\0';
    }
    if (state == WIFI_CONNECTING || state == WIFI_DISCONNECTED)
        g_state.ap_ssid[0] = '\0';
    clock_gettime(CLOCK_MONOTONIC, &g_state.last_progress[WIFI_MANAGER_INDEX]);
    pthread_mutex_unlock(&g_state_mutex);
}

void state_snapshot(system_snapshot_t *s)
{
    pthread_mutex_lock(&g_state_mutex);
    s->wifi_state = g_state.wifi_state;
    memcpy(s->ssid, g_state.ssid, sizeof(s->ssid));
    memcpy(s->ip, g_state.ip, sizeof(s->ip));
    memcpy(s->ap_ssid, g_state.ap_ssid, sizeof(s->ap_ssid));
    memcpy(s->relay_state, g_state.relay_state, sizeof(s->relay_state));
    pthread_mutex_unlock(&g_state_mutex);
}
