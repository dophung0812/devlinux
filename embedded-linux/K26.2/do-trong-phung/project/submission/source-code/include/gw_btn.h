#ifndef GW_BTN_H
#define GW_BTN_H
#include <linux/types.h>
#define GW_BTN_DEVICE_NAME "gw_btn"
#define GW_BTN_EVENT_PRESS 1U
#define GW_BTN_EVENT_RELEASE 2U
struct gw_btn_event {
    __u64 timestamp_ns;
    __u8 type;
    __u8 level;
    __u8 reserved[6];
};
#endif
