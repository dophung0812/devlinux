#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>

static int set_mode(int fd, const char *mode)
{
    size_t len = 1;
    ssize_t n = write(fd, mode, len);
    if (n != (ssize_t)len) {
        perror("ghi chế độ LED");
        return -1;
    }
    return 0;
}

int main(void)
{
    int fd = open("/dev/gw_led", O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        perror("mở /dev/gw_led");
        return 1;
    }
    if (set_mode(fd, "1") < 0) goto fail;
    sleep(2);
    if (set_mode(fd, "2") < 0) goto fail;
    sleep(4);
    if (set_mode(fd, "0") < 0) goto fail;
    close(fd);
    return 0;
fail:
    close(fd);
    return 1;
}
