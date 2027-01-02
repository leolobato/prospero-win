/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pw_loading_art.h"
#include <string.h>

enum { DDS_HEADER = 128, DDS_MAX = 4096 };

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* A 5:6:5 colour as 8-bit red, green and blue. */
static void rgb565(uint32_t c, uint32_t *rgb)
{
    const uint32_t r = c >> 11 & 31u, g = c >> 5 & 63u, b = c & 31u;
    rgb[0] = r << 3 | r >> 2;
    rgb[1] = g << 2 | g >> 4;
    rgb[2] = b << 3 | b >> 2;
}

/* Adds the red, green and blue of the picture's pixel (x, y) to sum. */
static void add_pixel(const uint8_t *blocks, uint32_t blocks_x, uint32_t x, uint32_t y, uint32_t *sum)
{
    const uint8_t *block = blocks + ((size_t)(y / 4) * blocks_x + x / 4) * 8;
    const uint32_t c0 = (uint32_t)block[0] | (uint32_t)block[1] << 8;
    const uint32_t c1 = (uint32_t)block[2] | (uint32_t)block[3] << 8;
    const uint32_t index = block[4 + (y & 3u)] >> ((x & 3u) * 2) & 3u;
    uint32_t a[3], b[3];

    rgb565(c0, a);
    rgb565(c1, b);
    for (int i = 0; i < 3; i++) {
        if (index == 0) sum[i] += a[i];
        else if (index == 1) sum[i] += b[i];
        else if (c0 > c1) sum[i] += index == 2 ? (2 * a[i] + b[i]) / 3 : (a[i] + 2 * b[i]) / 3;
        else sum[i] += index == 2 ? (a[i] + b[i]) / 2 : 0;
    }
}

int pw_loading_art_decode(const uint8_t *dds, size_t bytes, uint32_t *pixels, uint32_t width,
                          uint32_t height, uint32_t stride, uint32_t dim)
{
    if (!dds || !pixels || !width || !height || stride < width || bytes < DDS_HEADER) return -1;
    if (memcmp(dds, "DDS ", 4) != 0 || le32(dds + 4) != 124 || memcmp(dds + 84, "DXT1", 4) != 0) return -1;
    const uint32_t src_h = le32(dds + 12), src_w = le32(dds + 16);
    if (!src_w || !src_h || src_w > DDS_MAX || src_h > DDS_MAX || (src_w | src_h) & 3u) return -1;
    const uint32_t blocks_x = src_w / 4, blocks_y = src_h / 4;
    if (bytes - DDS_HEADER < (size_t)blocks_x * blocks_y * 8) return -1;
    if (dim > 256) dim = 256;

    /* Fill the image: the same scale both ways, the overflow cut off evenly. */
    uint32_t span_w = src_w, span_h = src_h;
    if ((uint64_t)src_w * height > (uint64_t)src_h * width) span_w = (uint32_t)((uint64_t)src_h * width / height);
    else span_h = (uint32_t)((uint64_t)src_w * height / width);
    const uint32_t left = (src_w - span_w) / 2, top = (src_h - span_h) / 2;

    for (uint32_t y = 0; y < height; y++) {
        uint32_t *row = pixels + (size_t)y * stride;
        for (uint32_t x = 0; x < width; x++) {
            /* The mean of four points of the pixel: a picture twice the size
             * is averaged, one of the same size is copied. */
            uint32_t sum[3] = { 0, 0, 0 };
            for (uint32_t s = 0; s < 4; s++)
                add_pixel(dds + DDS_HEADER, blocks_x,
                          left + (uint32_t)(((uint64_t)x * 4 + 1 + (s & 1u) * 2) * span_w / (width * 4)),
                          top + (uint32_t)(((uint64_t)y * 4 + 1 + (s >> 1) * 2) * span_h / (height * 4)), sum);
            for (int i = 0; i < 3; i++) sum[i] = (sum[i] * dim >> 8) / 4;
            row[x] = sum[0] << 16 | sum[1] << 8 | sum[2];
        }
    }
    return 0;
}
