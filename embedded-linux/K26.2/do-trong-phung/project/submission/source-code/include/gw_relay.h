#ifndef GW_RELAY_H
#define GW_RELAY_H
#include <linux/ioctl.h>
#include <linux/types.h>
#define GW_RELAY_DEVICE_NAME "gw_relay"
#define GW_RELAY_OFF 0U
#define GW_RELAY_ON 1U
#define GW_RELAY_COUNT 4U
struct relay_ioctl_data { __u32 id; __u32 state; };
#define GW_RELAY_IOC_SET _IOW('R', 1, struct relay_ioctl_data)
#define GW_RELAY_IOC_GET _IOWR('R', 2, struct relay_ioctl_data)
#endif
