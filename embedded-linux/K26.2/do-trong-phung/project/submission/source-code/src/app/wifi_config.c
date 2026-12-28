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
#include <ctype.h>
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
    size_t i, ssid_len, password_len;
    if (!c)
        return 0;
    ssid_len = strnlen(c->ssid, sizeof(c->ssid));
    password_len = strnlen(c->password, sizeof(c->password));
    if (ssid_len == 0 || ssid_len > 32 || password_len > 64)
        return 0;
    for (i = 0; i < ssid_len; i++)
        if ((unsigned char)c->ssid[i] < 0x20 ||
            (unsigned char)c->ssid[i] == 0x7f)
            return 0;
    for (i = 0; i < password_len; i++)
        if ((unsigned char)c->password[i] < 0x20 ||
            (unsigned char)c->password[i] == 0x7f)
            return 0;
    if (password_len == 0)
        return 1;
    if (password_len >= 8 && password_len <= 63)
        return 1;
    if (password_len == 64) {
        for (i = 0; i < password_len; i++)
            if (!isxdigit((unsigned char)c->password[i]))
                return 0;
        return 1;
    }
    return 0;
}

int wifi_config_load(wifi_request_t *cfg)
{
    struct wifi_config_file f;
    struct stat st;
    int fd;
    size_t done = 0;
    ssize_t n;
    unsigned char extra;

    if (!cfg)
        return -1;
    memset(cfg, 0, sizeof(*cfg));
    fd = open(CONFIG_PATH, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return -1;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) ||
        (st.st_mode & 077) != 0 || st.st_size != (off_t)sizeof(f)) {
        close(fd);
        return -1;
    }
    while (done < sizeof(f)) {
        n = read(fd, (unsigned char *)&f + done, sizeof(f) - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        done += (size_t)n;
    }
    if (done != sizeof(f)) {
        close(fd);
        secure_zero(&f, sizeof(f));
        return -1;
    }
    do { n = read(fd, &extra, 1); } while (n < 0 && errno == EINTR);
    close(fd);
    if (n != 0 || f.magic != CONFIG_MAGIC ||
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
    if (!config_valid(cfg)) {
        secure_zero(cfg, sizeof(*cfg));
        return -1;
    }
    return 0;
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
    {
        wifi_request_t current = {0};
        if (wifi_config_load(&current) == 0 &&
            !strcmp(current.ssid, cfg->ssid) &&
            !strcmp(current.password, cfg->password)) {
            secure_zero(&current, sizeof(current));
            return 0;
        }
        secure_zero(&current, sizeof(current));
    }

    if (lstat("/etc/devlinux", &st) < 0) {
        if (errno != ENOENT)
            return -1;
        if (mkdir("/etc/devlinux", 0700) < 0 && errno != EEXIST)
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
