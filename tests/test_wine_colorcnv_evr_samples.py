#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Run the colour converter's buffer lookup (patch 1065's sample_get_buffer)
against model samples.

A movie the EVR plays through the colour converter never showed: the EVR
allocator's video samples do not implement ConvertToContiguousBuffer()
(E_NOTIMPL, as on Windows), and the converter took its input and output
buffers only that way, so every frame failed. A sample with one buffer now
gives that buffer; a sample whose contiguous buffer works still gives that
one, and a sample with several buffers and no contiguous one still fails.
ProcessInput and ProcessOutput both take their buffers through the lookup.
The control runs the converter's former call, ConvertToContiguousBuffer()
alone, which fails on the EVR's sample.

color_converter.c is a stock Wine file, so the lookup is taken from the
patch's added lines, without a Wine checkout."""
from pathlib import Path
import os
import re
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
FIX = ROOT / "wine/patches/1065-colorcnv-accept-evr-video-samples.patch"
SIGNATURE = "static HRESULT sample_get_buffer(IMFSample *sample, IMFMediaBuffer **buffer)"


def added_function(patch, signature):
    """The definition that starts with signature, from the patch's added lines."""
    lines = [line[1:] for line in patch.splitlines() if line.startswith("+") and not line.startswith("+++")]
    source = "\n".join(lines)
    match = re.search(r"^" + re.escape(signature), source, re.M)
    assert match, signature
    end = source.index("\n{", match.start()) + 2
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[match.start():end]


HARNESS = r'''
#include <assert.h>
#include <stdio.h>

typedef int HRESULT;
typedef unsigned int DWORD;
#define S_OK ((HRESULT)0)
#define E_NOTIMPL ((HRESULT)0x80004001u)
#define E_INVALIDARG ((HRESULT)0x80070057u)
#define SUCCEEDED(hr) ((HRESULT)(hr) >= 0)
#define FAILED(hr) ((HRESULT)(hr) < 0)

typedef struct buffer { int id; } IMFMediaBuffer;
typedef struct sample
{
    int contiguous;      /* ConvertToContiguousBuffer() works */
    DWORD count;
    IMFMediaBuffer buffers[2], merged;
} IMFSample;

static HRESULT IMFSample_ConvertToContiguousBuffer(IMFSample *sample, IMFMediaBuffer **buffer)
{
    if (!sample->contiguous) return E_NOTIMPL;
    *buffer = &sample->merged;
    return S_OK;
}

static HRESULT IMFSample_GetBufferCount(IMFSample *sample, DWORD *count)
{
    *count = sample->count;
    return S_OK;
}

static HRESULT IMFSample_GetBufferByIndex(IMFSample *sample, DWORD index, IMFMediaBuffer **buffer)
{
    if (index >= sample->count) return E_INVALIDARG;
    *buffer = &sample->buffers[index];
    return S_OK;
}

#ifdef CONTROL
static HRESULT sample_get_buffer(IMFSample *sample, IMFMediaBuffer **buffer)
{
    return IMFSample_ConvertToContiguousBuffer(sample, buffer);
}
#else
/*CODE*/
#endif

int main(void)
{
    IMFSample evr = {0, 1, {{1}, {2}}, {9}}, memory = {1, 2, {{1}, {2}}, {9}}, split = {0, 2, {{1}, {2}}, {9}};
    IMFMediaBuffer *buffer = NULL;

    /* the EVR allocator's video sample: one surface buffer, no contiguous copy */
    HRESULT hr = sample_get_buffer(&evr, &buffer);
#ifdef CONTROL
    assert(hr == E_NOTIMPL);
    printf("control: E_NOTIMPL\n");
    return 0;
#endif
    assert(hr == S_OK && buffer == &evr.buffers[0]);
    /* a sample whose contiguous buffer works keeps using it */
    buffer = NULL;
    assert(sample_get_buffer(&memory, &buffer) == S_OK && buffer == &memory.merged);
    /* several buffers and no contiguous one: the error stays */
    buffer = NULL;
    assert(sample_get_buffer(&split, &buffer) == E_NOTIMPL && !buffer);
    return 0;
}
'''


def build_and_run(folder, name, code, defines=()):
    (folder / f"{name}.c").write_text(HARNESS.replace("/*CODE*/", code))
    command = shlex.split(os.environ.get("CC", "cc")) + shlex.split(os.environ.get("CFLAGS", "-O2"))
    # -UNDEBUG: the checks are asserts, and inherited flags must not turn them off.
    command += ["-std=gnu11", "-UNDEBUG", "-Wno-unused-function", "-Wno-unused-parameter"]
    command += [f"-D{d}" for d in defines]
    subprocess.run(command + [str(folder / f"{name}.c"), "-o", str(folder / name)], check=True)
    return subprocess.run([str(folder / name)], check=True, capture_output=True, text=True).stdout


def main():
    patch = FIX.read_text()
    code = added_function(patch, SIGNATURE)
    removed = [line for line in patch.splitlines() if line.startswith("-") and not line.startswith("---")]
    added = [line for line in patch.splitlines() if line.startswith("+") and not line.startswith("+++")]
    # Both directions of the transform stop calling ConvertToContiguousBuffer() themselves.
    assert sum("IMFSample_ConvertToContiguousBuffer(sample, &buffer)" in line for line in removed) == 1
    assert sum("IMFSample_ConvertToContiguousBuffer(output->pSample, &buffer)" in line for line in removed) == 1
    assert sum("sample_get_buffer(sample, &buffer)" in line for line in added) == 1
    assert sum("sample_get_buffer(output->pSample, &buffer)" in line for line in added) == 1
    with tempfile.TemporaryDirectory() as directory:
        folder = Path(directory)
        build_and_run(folder, "colorcnv", code)
        assert build_and_run(folder, "colorcnv-control", code, ["CONTROL"]) == "control: E_NOTIMPL\n"
    print("wine colorcnv evr samples passed: an EVR video sample gives its one buffer, a contiguous buffer is still "
          "preferred, several buffers still fail; input and output both use it; the control without 1065 fails")


if __name__ == "__main__":
    main()
