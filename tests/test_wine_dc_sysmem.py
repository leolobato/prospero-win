#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Keep the system memory of a wined3d texture that has a DC (patch 1071).

A DC made with D3DKMTCreateDCFromMemory() keeps pointing at the memory it was
made from. wined3d_texture_evict_sysmem() freed a texture's system memory
whatever DCs it had, and the no3d swapchain's front buffer has one for its
whole life: the window is painted from it. A DirectDraw game copied its still
cleared primary surface over the whole front buffer, which only marks the
front buffer cleared (texture2d_blt validates WINED3D_LOCATION_CLEARED), and
that evicted the memory under the DC. The next copy allocated new memory, and
the window kept showing the freed block.

The model runs wined3d_texture_validate_location(), wined3d_texture_evict_sysmem()
and wined3d_texture_has_dc(), taken from the patch, on a texture whose only
location is its system memory, as wined3d_texture_create_dc() leaves it. With
the patch, a texture with a DC on any sub-resource keeps its memory when a
cleared location is validated, and one without a DC still has it evicted. The
control builds the same functions as they were before the patch, and frees the
memory under the DC.

texture.c is a stock Wine file, so the functions are taken from the patch,
without a Wine checkout."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

from test_wine_media_source_stop import file_text, function

ROOT = Path(__file__).resolve().parents[1]
FIX = ROOT / "wine/patches/1071-wined3d-keep-the-system-memory-of-a-texture-with-a-dc.patch"
FILE = "dlls/wined3d/texture.c"
HAS_DC = "static bool wined3d_texture_has_dc(const struct wined3d_texture *texture)"
FUNCTIONS = (
    "static void wined3d_texture_evict_sysmem(struct wined3d_texture *texture)",
    "void wined3d_texture_validate_location(struct wined3d_texture *texture,",
)

HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t DWORD;
typedef void *HDC;
#define TRACE(...) ((void)0)
#define ERR(...) ((void)0)
#define wined3d_debug_location(location) ""

#define WINED3D_LOCATION_SYSMEM 0x00000002u
#define WINED3D_LOCATION_CLEARED 0x00000004u
#define WINED3D_TEXTURE_CONVERTED 0x00000001u
#define WINED3D_TEXTURE_DYNAMIC_MAP_THRESHOLD 50

struct wined3d_resource { void *heap_memory; uint32_t pin_sysmem : 1; };
struct wined3d_texture_sub_resource { DWORD locations; };
struct wined3d_dc_info { HDC dc; void *bitmap; };
struct wined3d_texture
{
    struct wined3d_resource resource;
    DWORD flags;
    unsigned int level_count, layer_count;
    unsigned int download_count, sysmem_count;
    struct wined3d_dc_info *dc_info;
    struct wined3d_texture_sub_resource sub_resources[2];
};

static void *freed;
static void wined3d_resource_free_sysmem(struct wined3d_resource *resource)
{
    freed = resource->heap_memory;
    resource->heap_memory = NULL;
}

/*CODE*/

/* a texture as wined3d_texture_create_dc() leaves it: the system memory is its only location */
static void make_texture(struct wined3d_texture *texture, unsigned int levels, void *memory)
{
    unsigned int i;

    memset(texture, 0, sizeof(*texture));
    texture->resource.heap_memory = memory;
    texture->level_count = levels;
    texture->layer_count = 1;
    for (i = 0; i < levels; ++i)
        texture->sub_resources[i].locations = WINED3D_LOCATION_SYSMEM;
    texture->sysmem_count = levels;
    freed = NULL;
}

int main(int argc, char **argv)
{
    static char memory[640 * 480];
    struct wined3d_dc_info dcs[2] = {{0}};
    struct wined3d_texture texture;
    bool control = argc > 1 && !strcmp(argv[1], "control");

    /* the front buffer: a DC on its only sub-resource, then a cleared full-rect copy */
    make_texture(&texture, 1, memory);
    dcs[0].dc = (HDC)0x1234;
    texture.dc_info = dcs;
    wined3d_texture_validate_location(&texture, 0, WINED3D_LOCATION_CLEARED);
    if (control)
    {
        assert(freed == memory && !texture.resource.heap_memory);
        printf("control: the memory under the DC was freed\n");
        return 0;
    }
    assert(!freed && texture.resource.heap_memory == memory);
    assert(texture.sub_resources[0].locations == (WINED3D_LOCATION_SYSMEM | WINED3D_LOCATION_CLEARED));

    /* a DC on the second level only keeps the texture's memory as well */
    make_texture(&texture, 2, memory);
    dcs[0].dc = NULL;
    dcs[1].dc = (HDC)0x5678;
    texture.dc_info = dcs;
    wined3d_texture_validate_location(&texture, 0, WINED3D_LOCATION_CLEARED);
    wined3d_texture_validate_location(&texture, 1, WINED3D_LOCATION_CLEARED);
    assert(!freed && texture.resource.heap_memory == memory);

    /* DC info left from a DC since destroyed: the memory goes as before */
    make_texture(&texture, 1, memory);
    dcs[0].dc = dcs[1].dc = NULL;
    texture.dc_info = dcs;
    wined3d_texture_validate_location(&texture, 0, WINED3D_LOCATION_CLEARED);
    assert(freed == memory && !texture.resource.heap_memory);
    assert(texture.sub_resources[0].locations == WINED3D_LOCATION_CLEARED);

    /* a texture that never had a DC is evicted as before */
    make_texture(&texture, 1, memory);
    wined3d_texture_validate_location(&texture, 0, WINED3D_LOCATION_CLEARED);
    assert(freed == memory && !texture.resource.heap_memory);

    printf("kept: a texture with a DC keeps its memory, one without is evicted\n");
    return 0;
}
'''


def build(folder, name, code):
    (folder / f"{name}.c").write_text(HARNESS.replace("/*CODE*/", code))
    command = shlex.split(os.environ.get("CC", "cc")) + shlex.split(os.environ.get("CFLAGS", "-O2"))
    # -UNDEBUG: the checks are asserts, and inherited flags must not turn them off.
    command += ["-std=gnu11", "-UNDEBUG", "-Wno-unused-function", "-Wno-unused-parameter"]
    subprocess.run(command + [str(folder / f"{name}.c"), "-o", str(folder / name)], check=True)
    return folder / name


def run(binary, *args):
    return subprocess.run([str(binary), *args], check=True, capture_output=True, text=True, timeout=30).stdout


def code(patch, side):
    text = file_text(patch, FILE, side)
    functions = [function(text, f) for f in FUNCTIONS]
    if side == "+":
        functions.insert(0, function(text, HAS_DC))
    else:
        assert HAS_DC not in text, "the control build already checks for DCs"
    return "\n\n".join(functions)


def main():
    patch = FIX.read_text()
    with tempfile.TemporaryDirectory() as directory:
        folder = Path(directory)
        fixed = build(folder, "dc-sysmem", code(patch, "+"))
        assert run(fixed) == "kept: a texture with a DC keeps its memory, one without is evicted\n", run(fixed)
        control = build(folder, "dc-sysmem-control", code(patch, "-"))
        assert run(control, "control") == "control: the memory under the DC was freed\n", run(control, "control")
    print("wine dc sysmem passed: a texture with a DC on any sub-resource keeps its system memory when a cleared "
          "location is validated, one without a DC is still evicted; the control without 1071 frees the memory "
          "under the DC")


if __name__ == "__main__":
    main()
