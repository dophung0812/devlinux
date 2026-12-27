#ifndef DISPLAY_H
#define DISPLAY_H
#include <stddef.h>
#include <gpiod.h>
typedef struct {
    int spi_fd;
    void *display_buffer;
    size_t buffer_size;
    struct gpiod_chip *chip;
    struct gpiod_line *dc_line, *reset_line, *blk_line;
} display_context_t;
int display_init(display_context_t *ctx);
void display_deinit(display_context_t *ctx);
void *display_thread(void *arg);
#endif
