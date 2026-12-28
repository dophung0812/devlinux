#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stddef.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <stdlib.h>
#include "wifi_manager.h"

#define CONFIG_PATH "/etc/devlinux/wifi.conf"
#define CONFIG_MAGIC 0x47575431U
#define CONFIG_VERSION 1U

struct wifi_config_file {
    uint32_t magic;
    uint16_t version;
    uint16_t data_len;
    char ssid[33];
    char password[65];
    uint32_t crc32;
};

static uint32_t crc32_calc(const unsigned char *p, size_t n)
{
    uint32_t crc = 0xffffffffU;
    size_t i;
    int b;
    for (i = 0; i < n; i++) {
        crc ^= p[i];
        for (b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xedb88320U & (-(int)(crc & 1U)));
    }
    return ~crc;
}

static int config_valid(const wifi_request_t *c)
{
    return strnlen(c->ssid, sizeof(c->ssid)) > 0 &&
           strnlen(c->ssid, sizeof(c->ssid)) <= 32 &&
           strnlen(c->password, sizeof(c->password)) <= 64;
}

int wifi_config_load(wifi_request_t *cfg)
{
    struct wifi_config_file f;
    int fd = open(CONFIG_PATH, O_RDONLY | O_CLOEXEC);
    ssize_t n;
    if (fd < 0) return -1;
    n = read(fd, &f, sizeof(f));
    close(fd);
    if (n != sizeof(f) || f.magic != CONFIG_MAGIC ||
        f.version != CONFIG_VERSION ||
        f.data_len != sizeof(f.ssid) + sizeof(f.password) ||
        f.ssid[32] != '\0' || f.password[64] != '\0' ||
        f.crc32 != crc32_calc((const unsigned char *)&f,
                              offsetof(struct wifi_config_file, crc32))) {
        secure_zero(&f, sizeof(f));
        return -1;
    }
    memset(cfg, 0, sizeof(*cfg));
    memcpy(cfg->ssid, f.ssid, sizeof(cfg->ssid));
    memcpy(cfg->password, f.password, sizeof(cfg->password));
    secure_zero(&f, sizeof(f));
    return config_valid(cfg) ? 0 : -1;
}

static int write_full(int fd, const void *buffer, size_t length)
{
    const unsigned char *p = buffer;
    size_t done = 0;
    while (done < length) {
        ssize_t n = write(fd, p + done, length - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        done += (size_t)n;
    }
    return 0;
}

int wifi_config_save(const wifi_request_t *cfg)
{
    struct wifi_config_file f;
    struct stat st;
    char tmp[] = CONFIG_PATH ".tmp.XXXXXX";
    int fd = -1, dirfd = -1, ret = -1;

    if (!config_valid(cfg))
        return -1;

    if (lstat("/etc/devlinux", &st) < 0) {
        if (errno != ENOENT || mkdir("/etc/devlinux", 0700) < 0)
            return -1;
        if (lstat("/etc/devlinux", &st) < 0)
            return -1;
    }
    if (!S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
        return -1;
    }

    memset(&f, 0, sizeof(f));
    f.magic = CONFIG_MAGIC;
    f.version = CONFIG_VERSION;
    f.data_len = sizeof(f.ssid) + sizeof(f.password);
    memcpy(f.ssid, cfg->ssid, sizeof(f.ssid));
    memcpy(f.password, cfg->password, sizeof(f.password));
    f.crc32 = crc32_calc((const unsigned char *)&f,
                         offsetof(struct wifi_config_file, crc32));

    fd = mkstemp(tmp);
    if (fd < 0)
        goto out;
    if (fchmod(fd, 0600) < 0 || write_full(fd, &f, sizeof(f)) < 0 ||
        fsync(fd) < 0)
        goto out;
    if (close(fd) < 0) {
        fd = -1;
        goto out;
    }
    fd = -1;

    if (rename(tmp, CONFIG_PATH) < 0)
        goto out;

    dirfd = open("/etc/devlinux", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirfd < 0 || fsync(dirfd) < 0)
        goto out;
    ret = 0;

out:
    if (fd >= 0)
        close(fd);
    if (dirfd >= 0)
        close(dirfd);
    if (ret < 0)
        unlink(tmp);
    secure_zero(&f, sizeof(f));
    return ret;
}
