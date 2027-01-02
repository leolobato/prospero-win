/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "../src/pw_loading_art.h"
#include "../src/pw_spinner.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { W = 16, H = 8, OUT_W = 8, OUT_H = 4 };
static uint8_t dds[128 + (W / 4) * (H / 4) * 8];
static uint32_t image[PW_SPINNER_WIDTH * PW_SPINNER_HEIGHT];

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

/* A BC1 block of one colour: both end colours the same, every index 0. */
static void block(uint32_t n, uint32_t rgb565)
{
    uint8_t *b = dds + 128 + n * 8;
    b[0] = b[2] = (uint8_t)rgb565; b[1] = b[3] = (uint8_t)(rgb565 >> 8);
    memset(b + 4, 0, 4);
}

int main(void)
{
    uint32_t out[OUT_W * OUT_H], full[W * H];

    memcpy(dds, "DDS ", 4);
    put32(dds + 4, 124); put32(dds + 12, H); put32(dds + 16, W);
    memcpy(dds + 84, "DXT1", 4);
    /* Left half red, right half blue; the bottom row of blocks green. */
    block(0, 0xf800); block(1, 0xf800); block(2, 0x001f); block(3, 0x001f);
    for (uint32_t n = 4; n < 8; n++) block(n, 0x07e0);

    /* Full brightness: B,G,R,X with the X byte clear, halves and rows in place. */
    memset(out, 0xab, sizeof(out));
    assert(pw_loading_art_decode(dds, sizeof(dds), out, OUT_W, OUT_H, OUT_W, 256) == 0);
    assert(out[0] == 0x00ff0000u && out[OUT_W - 1] == 0x000000ffu && out[(OUT_H - 1) * OUT_W] == 0x0000ff00u);
    assert(out[OUT_W / 2 - 1] == 0x00ff0000u && out[OUT_W / 2] == 0x000000ffu);
    /* Dimmed to half. */
    assert(pw_loading_art_decode(dds, sizeof(dds), out, OUT_W, OUT_H, OUT_W, 128) == 0);
    assert(out[0] == 0x007f0000u && out[OUT_W - 1] == 0x0000007fu);
    /* A taller image than the picture: filled, the sides cut off evenly, so
     * the middle column still splits red from blue. */
    uint32_t tall[4 * 8];
    assert(pw_loading_art_decode(dds, sizeof(dds), tall, 4, 8, 4, 256) == 0);
    assert(tall[1] == 0x00ff0000u && tall[2] == 0x000000ffu && tall[7 * 4 + 1] == 0x0000ff00u);
    /* The two-colour mode (c0 <= c1): index 2 is the mean, index 3 black. */
    uint8_t *b = dds + 128;
    b[0] = 0x00; b[1] = 0x00; b[2] = 0xff; b[3] = 0xff;
    b[4] = 0x02 | 0x03 << 2;
    assert(pw_loading_art_decode(dds, sizeof(dds), full, W, H, W, 256) == 0);
    assert(full[0] == 0x007f7f7fu && full[1] == 0);
    /* The four-colour mode (c0 > c1): index 2 is two thirds of c0. */
    b[0] = 0xff; b[1] = 0xff; b[2] = 0x00; b[3] = 0x00;
    assert(pw_loading_art_decode(dds, sizeof(dds), full, W, H, W, 256) == 0);
    assert(full[0] == 0x00aaaaaau && full[1] == 0x00555555u);

    /* Half the size: four pixels of two colours give their mean. */
    memset(b + 4, 0x44, 4);      /* columns: c0, c1, c0, c1 */
    assert(pw_loading_art_decode(dds, sizeof(dds), out, OUT_W, OUT_H, OUT_W, 256) == 0);
    assert(out[0] == 0x007f7f7fu && out[1] == 0x007f7f7fu);

    /* Refused, and the image untouched: a short file, another format, sizes
     * that are not whole blocks or too large, missing arguments. */
    memset(out, 0xab, sizeof(out));
    assert(pw_loading_art_decode(dds, sizeof(dds) - 1, out, OUT_W, OUT_H, OUT_W, 256) == -1);
    memcpy(dds + 84, "DXT5", 4);
    assert(pw_loading_art_decode(dds, sizeof(dds), out, OUT_W, OUT_H, OUT_W, 256) == -1);
    memcpy(dds + 84, "DXT1", 4);
    put32(dds + 16, W + 1);
    assert(pw_loading_art_decode(dds, sizeof(dds), out, OUT_W, OUT_H, OUT_W, 256) == -1);
    put32(dds + 16, 8192);
    assert(pw_loading_art_decode(dds, sizeof(dds), out, OUT_W, OUT_H, OUT_W, 256) == -1);
    put32(dds + 16, W);
    assert(pw_loading_art_decode(NULL, sizeof(dds), out, OUT_W, OUT_H, OUT_W, 256) == -1);
    assert(pw_loading_art_decode(dds, sizeof(dds), out, OUT_W, OUT_H, OUT_W - 1, 256) == -1);
    assert(out[0] == 0xababababu);

    /* The ring over a picture: the picture stays where no dot is, the dots
     * are brighter than it, and the ring sits in the lower part. */
    for (size_t i = 0; i < sizeof(image) / 4; i++) image[i] = 0x00203040u;
    pw_spinner_draw_over(image, PW_SPINNER_WIDTH, PW_SPINNER_HEIGHT, PW_SPINNER_WIDTH, 0);
    uint32_t lit = 0, top = PW_SPINNER_HEIGHT, bottom = 0;
    for (uint32_t y = 0; y < PW_SPINNER_HEIGHT; y++)
        for (uint32_t x = 0; x < PW_SPINNER_WIDTH; x++)
            if (image[y * PW_SPINNER_WIDTH + x] != 0x00203040u) {
                lit++;
                if (y < top) top = y;
                if (y > bottom) bottom = y;
            }
    assert(lit > 100 && top > PW_SPINNER_HEIGHT * 7 / 10 && bottom < PW_SPINNER_HEIGHT * 95 / 100);
    assert(image[0] == 0x00203040u);
    puts("loading art passed: BC1 picture decoded, scaled to fill and dimmed; bad files refused; ring drawn over it");
    return 0;
}
