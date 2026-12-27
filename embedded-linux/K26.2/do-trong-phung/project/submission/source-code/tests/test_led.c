#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
int main(void)
{
    int fd = open("/dev/gw_led", O_WRONLY);
    if (fd < 0) { perror("open /dev/gw_led"); return 1; }
    write(fd, "1", 1); sleep(2);
    write(fd, "2", 1); sleep(4);
    write(fd, "0", 1);
    close(fd);
    return 0;
}
