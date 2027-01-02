/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef PW_LOADING_ART_H
#define PW_LOADING_ART_H
/*
 * The picture behind the loading ring: the title's own PS5 Home background
 * (sce_sys/pic1.dds, or pic0.dds), which the launcher that made the title
 * wrote from the game's store art. Home shows it behind the tile the player
 * starts, so the game's loading screen carries on from it instead of going
 * black. A title without such a file keeps the ring on black.
 */
#include <stddef.h>
#include <stdint.h>

/* Decode a DDS file's bytes into a B,G,R,X image of width x height (stride
 * pixels a row), scaled to fill it and darkened to dim/256 of its brightness
 * so the ring stays readable. Takes what the PS5 takes for these files: a
 * plain DDS header with BC1 (DXT1) blocks and no more than 4096x4096 pixels.
 * Returns 0, or -1 for bytes it cannot use; the image is then untouched. */
int pw_loading_art_decode(const uint8_t *dds, size_t bytes, uint32_t *pixels, uint32_t width,
                          uint32_t height, uint32_t stride, uint32_t dim);
#endif
