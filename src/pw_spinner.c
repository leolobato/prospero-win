/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pw_spinner.h"
#include <string.h>

/* Where each dot sits on the ring, clockwise from the top: cos and sin of
 * -90, -60, ... 240 degrees. */
static const double ring_x[PW_SPINNER_DOTS] = {
    0.0, 0.5, 0.8660254037844386, 1.0, 0.8660254037844386, 0.5,
    0.0, -0.5, -0.8660254037844386, -1.0, -0.8660254037844386, -0.5,
};
static const double ring_y[PW_SPINNER_DOTS] = {
    -1.0, -0.8660254037844386, -0.5, 0.0, 0.5, 0.8660254037844386,
    1.0, 0.8660254037844386, 0.5, 0.0, -0.5, -0.8660254037844386,
};

/* The ring with its centre at (cx, cy), blended over the image. */
static void ring_over(uint32_t *pixels, uint32_t width, uint32_t height, uint32_t stride, uint32_t step,
                      double cx, double cy, double ring, double dot)
{
    const uint32_t turn = PW_SPINNER_DOTS * PW_SPINNER_SUBSTEPS;
    /* Where the light is, in dots from the top one. */
    const double head = (double)(step % turn) / PW_SPINNER_SUBSTEPS;

    for (uint32_t i = 0; i < PW_SPINNER_DOTS; i++) {
        /* How far behind the light this dot is, round the ring; the dot the
         * light is moving to brightens as it arrives. */
        double age = head - (double)i;
        if (age < 0.0) age += PW_SPINNER_DOTS;
        double level = age > PW_SPINNER_DOTS - 1.0 ? 55.0 + (age - (PW_SPINNER_DOTS - 1.0)) * 200.0
                                                    : 255.0 - age * 20.0;
        if (level < 55.0) level = 55.0;
        const double x0 = cx + ring * ring_x[i], y0 = cy + ring * ring_y[i];
        const int32_t top = (int32_t)(y0 - dot - 2), bottom = (int32_t)(y0 + dot + 2);
        const int32_t left = (int32_t)(x0 - dot - 2), right = (int32_t)(x0 + dot + 2);

        for (int32_t y = top < 0 ? 0 : top; y <= bottom && y < (int32_t)height; y++)
            for (int32_t x = left < 0 ? 0 : left; x <= right && x < (int32_t)width; x++) {
                /* A soft edge one pixel wide: 4 x 4 points of the pixel against the circle. */
                uint32_t inside = 0;
                for (uint32_t s = 0; s < 16; s++) {
                    const double dx = x + (s % 4 + 0.5) / 4.0 - x0, dy = y + (s / 4 + 0.5) / 4.0 - y0;
                    inside += dx * dx + dy * dy <= dot * dot;
                }
                if (inside) {
                    /* The dot's grey over what is there, by how much of the pixel it covers. */
                    uint32_t *p = pixels + (size_t)y * stride + (uint32_t)x;
                    const uint32_t value = (uint32_t)(level + 0.5), under = *p;
                    uint32_t out = 0;
                    for (uint32_t shift = 0; shift < 24; shift += 8)
                        out |= ((value * inside + (under >> shift & 0xffu) * (16u - inside) + 8u) / 16u) << shift;
                    *p = out;
                }
            }
    }
}

void pw_spinner_draw(uint32_t *pixels, uint32_t width, uint32_t height, uint32_t stride, uint32_t step)
{
    for (uint32_t y = 0; y < height; y++) memset(pixels + (size_t)y * stride, 0, (size_t)width * 4);
    ring_over(pixels, width, height, stride, step, width / 2.0, height / 2.0, height / 14.0, height / 90.0);
}

void pw_spinner_draw_over(uint32_t *pixels, uint32_t width, uint32_t height, uint32_t stride, uint32_t step)
{
    ring_over(pixels, width, height, stride, step, width / 2.0, height * 0.82, height / 22.0, height / 140.0);
}

int pw_spinner_frame_blank(const uint8_t *pixels, uint32_t width, uint32_t height, uint32_t stride_bytes)
{
    enum { COLUMNS = 32, ROWS = 18, LIMIT = 24, LIT = 8 };
    uint32_t lit = 0;

    if (!pixels || !width || !height) return 1;
    for (uint32_t r = 0; r < ROWS; r++) {
        const uint8_t *row = pixels + (size_t)((r * 2u + 1u) * height / (ROWS * 2u)) * stride_bytes;
        for (uint32_t c = 0; c < COLUMNS; c++) {
            const uint8_t *p = row + (size_t)((c * 2u + 1u) * width / (COLUMNS * 2u)) * 4u;
            if ((p[0] > LIMIT || p[1] > LIMIT || p[2] > LIMIT) && ++lit >= LIT) return 0;
        }
    }
    return 1;
}
