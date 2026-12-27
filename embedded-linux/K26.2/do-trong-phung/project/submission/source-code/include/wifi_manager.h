#ifndef WIFI_MANAGER_H
#define WIFI_MANAGER_H
#include "system_state.h"
void *wifi_manager_thread(void *arg);
int wifi_config_load(wifi_request_t *cfg);
int wifi_config_save(const wifi_request_t *cfg);
#endif
