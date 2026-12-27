#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include "gw_relay.h"
int main(void)
{
    int fd = open("/dev/gw_relay", O_RDWR);
    struct relay_ioctl_data d = {.id = 1, .state = GW_RELAY_ON};
    if (fd < 0) { perror("open /dev/gw_relay"); return 1; }
    if (ioctl(fd, GW_RELAY_IOC_SET, &d) < 0) { perror("relay ON"); close(fd); return 1; }
    sleep(2);
    d.state = GW_RELAY_OFF;
    if (ioctl(fd, GW_RELAY_IOC_SET, &d) < 0) { perror("relay OFF"); close(fd); return 1; }
    close(fd);
    return 0;
}
