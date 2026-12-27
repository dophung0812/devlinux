#ifndef SYSTEM_STATE_H
#define SYSTEM_STATE_H
#include <stdbool.h>
#include <stddef.h>
#include <signal.h>
#include <pthread.h>
#include <time.h>
#define WORKER_COUNT 5
typedef enum { WIFI_DISCONNECTED, WIFI_CONNECTING, WIFI_CONNECTED, WIFI_SOFT_AP } wifi_state_t;
typedef struct { char ssid[33]; char password[65]; } wifi_request_t;
enum { BTN_THREAD_INDEX, WIFI_MANAGER_INDEX, LED_THREAD_INDEX, DISPLAY_THREAD_INDEX, WEBSERVER_THREAD_INDEX };
typedef struct {
    wifi_state_t wifi_state;
    char ssid[33], ip[16], ap_ssid[33];
    int relay_state[4];
    wifi_request_t request_wifi;
    bool wifi_config_pending, softap_requested, display_fault, running;
    struct timespec last_progress[WORKER_COUNT];
} system_state_t;
typedef struct {
    wifi_state_t wifi_state;
    char ssid[33], ip[16], ap_ssid[33];
    int relay_state[4];
} system_snapshot_t;
extern system_state_t g_state;
extern pthread_mutex_t g_state_mutex, g_relay_fd_mutex;
extern pthread_cond_t g_state_cond;
extern volatile sig_atomic_t g_stop_requested;
extern int g_btn_fd, g_led_fd, g_relay_fd, g_listen_fd;
void secure_zero(void *ptr, size_t len);
int state_is_running(void);
void state_heartbeat(int index);
void state_set_wifi(wifi_state_t state);
void state_snapshot(system_snapshot_t *snapshot);
#endif
