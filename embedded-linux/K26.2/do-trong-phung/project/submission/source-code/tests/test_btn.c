#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include "gw_btn.h"

int main(void)
{
    int fd = open("/dev/gw_btn", O_RDONLY | O_NONBLOCK);
    struct pollfd p = {.fd = fd, .events = POLLIN};
    struct gw_btn_event ev;
    if (fd < 0) { perror("open /dev/gw_btn"); return 1; }
    puts("Nhan thuong de xem PRESS/RELEASE; giu nut it nhat 5 giay de xem LONG_PRESS.");
    while (poll(&p, 1, 30000) > 0) {
        if (read(fd, &ev, sizeof(ev)) == sizeof(ev)) {
            printf("event=%u level=%u timestamp_ns=%llu\n",
                   ev.type, ev.level, (unsigned long long)ev.timestamp_ns);
            if (ev.type == GW_BTN_EVENT_LONG_PRESS)
                puts("Kernel da xac nhan giu nut >= 5 giay.");
        }
    }
    close(fd);
    return 0;
}
