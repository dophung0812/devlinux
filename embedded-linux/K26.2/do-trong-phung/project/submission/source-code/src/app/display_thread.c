#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <syslog.h>
#include <sys/ioctl.h>
#include <errno.h>
#include <linux/spi/spidev.h>
#include "display.h"
#include "system_state.h"

#define TFT_W 240
#define TFT_H 320
#define SPI_SPEED 8000000U
#define BLK_ENABLED 0

static const unsigned char font5x7[96][5] = {
    [' '-32] = {0,0,0,0,0},
    ['.'-32] = {0,0x60,0x60,0,0},
    [':'-32] = {0,0x36,0x36,0,0},
    ['-'-32] = {0x08,0x08,0x08,0x08,0x08},
    ['/'-32] = {0x20,0x10,0x08,0x04,0x02},
    ['0'-32] = {0x3e,0x51,0x49,0x45,0x3e},
    ['1'-32] = {0,0x42,0x7f,0x40,0},
    ['2'-32] = {0x62,0x51,0x49,0x49,0x46},
    ['3'-32] = {0x22,0x49,0x49,0x49,0x36},
    ['4'-32] = {0x18,0x14,0x12,0x7f,0x10},
    ['5'-32] = {0x2f,0x49,0x49,0x49,0x31},
    ['6'-32] = {0x3e,0x49,0x49,0x49,0x32},
    ['7'-32] = {0x01,0x71,0x09,0x05,0x03},
    ['8'-32] = {0x36,0x49,0x49,0x49,0x36},
    ['9'-32] = {0x26,0x49,0x49,0x49,0x3e},
    ['A'-32] = {0x7e,0x11,0x11,0x11,0x7e},
    ['C'-32] = {0x3e,0x41,0x41,0x41,0x22},
    ['D'-32] = {0x7f,0x41,0x41,0x22,0x1c},
    ['E'-32] = {0x7f,0x49,0x49,0x49,0x41},
    ['F'-32] = {0x7f,0x09,0x09,0x09,0x01},
    ['I'-32] = {0,0x41,0x7f,0x41,0},
    ['N'-32] = {0x7f,0x04,0x08,0x10,0x7f},
    ['P'-32] = {0x7f,0x09,0x09,0x09,0x06},
    ['S'-32] = {0x46,0x49,0x49,0x49,0x31},
    ['T'-32] = {0x01,0x01,0x7f,0x01,0x01},
    ['W'-32] = {0x3f,0x40,0x38,0x40,0x3f},
    ['Y'-32] = {0x07,0x08,0x70,0x08,0x07},
    ['a'-32] = {0x20,0x54,0x54,0x54,0x78},
    ['b'-32] = {0x7f,0x48,0x44,0x44,0x38},
    ['c'-32] = {0x38,0x44,0x44,0x44,0x20},
    ['d'-32] = {0x38,0x44,0x44,0x48,0x7f},
    ['e'-32] = {0x38,0x54,0x54,0x54,0x18},
    ['f'-32] = {0x08,0x7e,0x09,0x01,0x02},
    ['g'-32] = {0x0c,0x52,0x52,0x52,0x3e},
    ['h'-32] = {0x7f,0x08,0x04,0x04,0x78},
    ['i'-32] = {0,0x44,0x7d,0x40,0},
    ['k'-32] = {0x7f,0x10,0x28,0x44,0},
    ['l'-32] = {0,0x41,0x7f,0x40,0},
    ['m'-32] = {0x7c,0x04,0x18,0x04,0x78},
    ['n'-32] = {0x7c,0x08,0x04,0x04,0x78},
    ['o'-32] = {0x38,0x44,0x44,0x44,0x38},
    ['p'-32] = {0x7c,0x14,0x14,0x14,0x08},
    ['r'-32] = {0x7c,0x08,0x04,0x04,0x08},
    ['s'-32] = {0x48,0x54,0x54,0x54,0x20},
    ['t'-32] = {0x04,0x3f,0x44,0x40,0x20},
    ['u'-32] = {0x3c,0x40,0x40,0x20,0x7c},
    ['w'-32] = {0x3c,0x40,0x30,0x40,0x3c},
    ['y'-32] = {0x0c,0x50,0x50,0x50,0x3c}
};

static int spi_write_full(int fd, const unsigned char *buffer, size_t length)
{
    size_t done = 0;
    while (done < length) {
        ssize_t n = write(fd, buffer + done, length - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        done += (size_t)n;
    }
    return 0;
}

static int dc(display_context_t *c, int value)
{
    return gpiod_line_set_value(c->dc_line, value);
}

static int command(display_context_t *c, unsigned char value)
{
    if (dc(c, 0) < 0) return -1;
    return spi_write_full(c->spi_fd, &value, 1);
}

static int data(display_context_t *c, const unsigned char *p, size_t n)
{
    if (dc(c, 1) < 0) return -1;
    return spi_write_full(c->spi_fd, p, n);
}

static void pixel(unsigned char *buf, int x, int y, unsigned short color)
{
    size_t off;
    if (x < 0 || x >= TFT_W || y < 0 || y >= TFT_H) return;
    off = ((size_t)y * TFT_W + (size_t)x) * 2;
    buf[off] = color >> 8;
    buf[off + 1] = color & 0xff;
}

static void draw_text(unsigned char *buf, int x, int y, const char *s)
{
    while (*s && x < TFT_W - 6) {
        unsigned char ch = (unsigned char)*s++;
        int col, row;
        if (ch < 32 || ch > 127) ch = '?';
        for (col = 0; col < 5; col++) {
            unsigned char bits = font5x7[ch - 32][col];
            for (row = 0; row < 7; row++)
                if (bits & (1U << row))
                    pixel(buf, x + col, y + row, 0xffff);
        }
        x += 6;
    }
}

static int flush_frame(display_context_t *c)
{
    unsigned char xaddr[4] = {0, 0, 0, TFT_W - 1};
    unsigned char yaddr[4] = {0, 0, (TFT_H - 1) >> 8, (TFT_H - 1) & 0xff};
    size_t off = 0;
    if (command(c, 0x2A) || data(c, xaddr, 4) ||
        command(c, 0x2B) || data(c, yaddr, 4) || command(c, 0x2C))
        return -1;
    if (dc(c, 1) < 0) return -1;
    while (off < c->buffer_size) {
        size_t n = c->buffer_size - off;
        if (n > 4096) n = 4096;
        if (spi_write_full(c->spi_fd,
                           (unsigned char *)c->display_buffer + off, n) < 0)
            return -1;
        off += n;
    }
    return 0;
}

int display_init(display_context_t *c)
{
    unsigned char mode = SPI_MODE_0, bits = 8;
    unsigned int speed = SPI_SPEED;
    memset(c, 0, sizeof(*c));
    c->spi_fd = -1;
    c->chip = gpiod_chip_open_by_name("gpiochip0");
    if (!c->chip) return -1;
    c->dc_line = gpiod_chip_get_line(c->chip, 25);
    c->reset_line = gpiod_chip_get_line(c->chip, 24);
    if (!c->dc_line || !c->reset_line ||
        gpiod_line_request_output(c->dc_line, "gateway-dc", 0) < 0 ||
        gpiod_line_request_output(c->reset_line, "gateway-reset", 1) < 0)
        goto fail;
    c->spi_fd = open("/dev/spidev0.0", O_RDWR | O_CLOEXEC);
    if (c->spi_fd < 0) goto fail;
    if (ioctl(c->spi_fd, SPI_IOC_WR_MODE, &mode) < 0 ||
        ioctl(c->spi_fd, SPI_IOC_WR_BITS_PER_WORD, &bits) < 0 ||
        ioctl(c->spi_fd, SPI_IOC_WR_MAX_SPEED_HZ, &speed) < 0)
        goto fail;
    if (gpiod_line_set_value(c->reset_line, 0) < 0)
        goto fail;
    usleep(20000);
    if (gpiod_line_set_value(c->reset_line, 1) < 0)
        goto fail;
    usleep(120000);
    if (command(c, 0x01) < 0) goto fail;
    usleep(150000);
    if (command(c, 0x11) < 0) goto fail;
    usleep(120000);
    if (command(c, 0x3A) < 0) goto fail;
    unsigned char fmt = 0x55;
    if (data(c, &fmt, 1) < 0 || command(c, 0x36) < 0) goto fail;
    fmt = 0x00;
    if (data(c, &fmt, 1) < 0 || command(c, 0x21) < 0 ||
        command(c, 0x13) < 0 || command(c, 0x29) < 0) goto fail;
    c->buffer_size = TFT_W * TFT_H * 2;
    c->display_buffer = calloc(1, c->buffer_size);
    if (!c->display_buffer) goto fail;
    if (BLK_ENABLED && c->blk_line)
        gpiod_line_set_value(c->blk_line, 1);
    return 0;
fail:
    display_deinit(c);
    return -1;
}

void display_deinit(display_context_t *c)
{
    if (c->display_buffer) free(c->display_buffer);
    if (c->spi_fd >= 0) close(c->spi_fd);
    if (c->dc_line) gpiod_line_release(c->dc_line);
    if (c->reset_line) gpiod_line_release(c->reset_line);
    if (c->blk_line) gpiod_line_release(c->blk_line);
    if (c->chip) gpiod_chip_close(c->chip);
    memset(c, 0, sizeof(*c));
    c->spi_fd = -1;
}

void *display_thread(void *arg)
{
    display_context_t *c = arg;
    char previous[160] = "";
    while (state_is_running()) {
        system_snapshot_t s;
        char a[64], b[64], d[64], key[160];
        state_snapshot(&s);
        if (s.wifi_state == WIFI_CONNECTED) {
            snprintf(a, sizeof(a), "Wi-Fi Connected");
            snprintf(b, sizeof(b), "SSID: %s", s.ssid);
            snprintf(d, sizeof(d), "IP: %s", s.ip);
        } else if (s.wifi_state == WIFI_SOFT_AP) {
            snprintf(a, sizeof(a), "Smart Config");
            snprintf(b, sizeof(b), "%s", s.ap_ssid);
            snprintf(d, sizeof(d), "192.168.4.1:8080");
        } else {
            snprintf(a, sizeof(a), "Wi-Fi Connecting");
            snprintf(b, sizeof(b), "Please wait");
            d[0] = '\0';
        }
        snprintf(key, sizeof(key), "%s|%s|%s", a, b, d);
        if (strcmp(key, previous)) {
            memset(c->display_buffer, 0, c->buffer_size);
            draw_text(c->display_buffer, 8, 24, a);
            draw_text(c->display_buffer, 8, 64, b);
            draw_text(c->display_buffer, 8, 104, d);
            if (flush_frame(c) < 0) {
                pthread_mutex_lock(&g_state_mutex);
                g_state.display_fault = true;
                pthread_mutex_unlock(&g_state_mutex);
                syslog(LOG_ERR, "TFT SPI transfer failed");
                break;
            }
            snprintf(previous, sizeof(previous), "%s", key);
        }
        state_heartbeat(DISPLAY_THREAD_INDEX);
        usleep(200000);
    }
    return NULL;
}
