#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Run the audio resampler's time conversions (patch 1067) at real sample rates.

The resampler counts time in 1 / (input rate * output rate). It kept that in an
AVRational, whose denominator is an int: at 48 kHz in and out the product,
2 304 000 000, overflows, av_rescale_rnd() refuses the negative factor and
every time becomes AV_NOPTS_VALUE. Its output samples then had no time, a
sample grabber sink refused them (MF_E_NO_SAMPLE_TIMESTAMP) and the media
session stalled: a movie with 48 kHz sound played through it stayed black and
silent. With the patch the denominator is a 64-bit integer, and a time goes in
and comes back out unchanged at 48/48 kHz, 44.1/48 kHz and 96/192 kHz.
The control runs the conversions the patch removes: they keep 44.1/48 kHz but
lose every time at 48/48 kHz.

resampler.c is a stock Wine file, so the conversions are taken from the patch's
added and removed lines, without a Wine checkout, and FFmpeg's rescaling is
modelled on libavutil's own av_rescale_rnd()."""
from pathlib import Path
import os
import re
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
FIX = ROOT / "wine/patches/1067-resampledmo-dont-use-avrational-as-time-base.patch"
TO_USER = "static INT64 resampler_time_to_user(struct resampler *impl, INT64 time)"
FROM_USER = "static INT64 resampler_time_from_user(struct resampler *impl, INT64 time)"


def function(lines, signature):
    """The definition that starts with signature in lines, a patch side with its context."""
    source = "\n".join(lines)
    match = re.search(r"^" + re.escape(signature), source, re.M)
    assert match, signature
    end = source.index("\n{", match.start()) + 2
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[match.start():end]


def side(patch, marker):
    """One side of the patch: its context lines and the lines starting with marker."""
    out = []
    for line in patch.splitlines():
        if line.startswith(("+++", "---", "@@", "diff ", "index ")):
            continue
        if line.startswith(" ") or line.startswith(marker):
            out.append(line[1:])
    return out


HARNESS = r'''
#include <assert.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>

typedef int64_t INT64;
typedef struct AVRational { int num, den; } AVRational;
enum AVRounding { AV_ROUND_ZERO = 0, AV_ROUND_INF = 1, AV_ROUND_DOWN = 2, AV_ROUND_UP = 3,
                  AV_ROUND_NEAR_INF = 5, AV_ROUND_PASS_MINMAX = 8192 };
#define AV_NOPTS_VALUE INT64_MIN

/* libavutil's av_rescale_rnd(): refuses a non-positive factor with INT64_MIN,
 * passes INT64_MIN and INT64_MAX through with AV_ROUND_PASS_MINMAX. */
static int64_t av_rescale_rnd(int64_t a, int64_t b, int64_t c, enum AVRounding rnd)
{
    __int128 r = 0;
    if (c <= 0 || b < 0) return INT64_MIN;
    if (rnd & AV_ROUND_PASS_MINMAX)
    {
        if (a == INT64_MIN || a == INT64_MAX) return a;
        rnd -= AV_ROUND_PASS_MINMAX;
    }
    if (a < 0) return -(uint64_t)av_rescale_rnd(-a, b, c, rnd ^ ((rnd >> 1) & 1));
    if (rnd == AV_ROUND_NEAR_INF) r = c / 2;
    else if (rnd & 1) r = c - 1;
    return (int64_t)(((__int128)a * b + r) / c);
}

static int64_t av_rescale_q_rnd(int64_t a, AVRational bq, AVRational cq, enum AVRounding rnd)
{
    return av_rescale_rnd(a, bq.num * (int64_t)cq.den, cq.num * (int64_t)bq.den, rnd);
}

#ifdef CONTROL
static const AVRational USER_TIME_BASE_Q = {1, 10000000};
struct resampler { AVRational time_base; };
static void init_base(struct resampler *impl, int in_rate, int out_rate)
{
    /* the removed lines: the int product wraps (-fwrapv), as it does on the console */
    impl->time_base.num = impl->time_base.den = 1;
    impl->time_base.den *= in_rate;
    impl->time_base.den *= out_rate;
}
#else
struct resampler { INT64 time_den; };
static void init_base(struct resampler *impl, int in_rate, int out_rate)
{
    impl->time_den = 1;
    impl->time_den *= in_rate;
    impl->time_den *= out_rate;
}
#endif

/*CODE*/

/* A time in 100 ns units survives the round trip through the resampler's units. */
static int round_trip(int in_rate, int out_rate, INT64 time)
{
    struct resampler impl;
    INT64 inner;
    init_base(&impl, in_rate, out_rate);
    inner = resampler_time_from_user(&impl, time);
    return inner != AV_NOPTS_VALUE && resampler_time_to_user(&impl, inner) == time;
}

int main(void)
{
    struct resampler impl;
    int at_44100 = round_trip(44100, 48000, 10000000);
    int at_48000 = round_trip(48000, 48000, 10000000);
#ifdef CONTROL
    printf("control: 44100/48000 %s, 48000/48000 %s\n", at_44100 ? "kept" : "lost", at_48000 ? "kept" : "lost");
    return 0;
#endif
    assert(at_44100 && at_48000);
    assert(round_trip(96000, 192000, 10000000) && round_trip(48000, 44100, 0));
    assert(round_trip(48000, 48000, 3600LL * 10000000)); /* an hour in */
    assert(round_trip(48000, 48000, -2000000));          /* a negative start, as after priming */
    /* one second at 48/48 kHz is 48000 * 48000 resampler units */
    init_base(&impl, 48000, 48000);
    assert(resampler_time_from_user(&impl, 10000000) == 2304000000LL);
    /* no time stays no time */
    assert(resampler_time_to_user(&impl, AV_NOPTS_VALUE) == AV_NOPTS_VALUE);
    return 0;
}
'''


def build_and_run(folder, name, code, defines=()):
    (folder / f"{name}.c").write_text(HARNESS.replace("/*CODE*/", code))
    command = shlex.split(os.environ.get("CC", "cc")) + shlex.split(os.environ.get("CFLAGS", "-O2"))
    # -UNDEBUG: the checks are asserts, and inherited flags must not turn them off.
    # -fwrapv: the control's int product wraps the way the console build's does.
    command += ["-std=gnu11", "-UNDEBUG", "-fwrapv", "-Wno-unused-function", "-Wno-unused-parameter"]
    command += [f"-D{d}" for d in defines]
    subprocess.run(command + [str(folder / f"{name}.c"), "-o", str(folder / name)], check=True)
    return subprocess.run([str(folder / name)], check=True, capture_output=True, text=True).stdout


def main():
    patch = FIX.read_text()
    new, old = side(patch, "+"), side(patch, "-")
    fixed = function(new, TO_USER) + "\n" + function(new, FROM_USER)
    former = function(old, TO_USER) + "\n" + function(old, FROM_USER)
    added = [line[1:].strip() for line in patch.splitlines() if line.startswith("+") and not line.startswith("+++")]
    # The base the harness builds is the one the patch sets up.
    for line in ("INT64 time_den;", "impl->time_den = 1;", "impl->time_den *= impl->input_frame.sample_rate;",
                 "impl->time_den *= impl->output_frame.sample_rate;"):
        assert line in added, line
    assert "time_base" not in "\n".join(added)
    with tempfile.TemporaryDirectory() as directory:
        folder = Path(directory)
        build_and_run(folder, "resampler", fixed)
        control = build_and_run(folder, "resampler-control", former, ["CONTROL"])
        assert control == "control: 44100/48000 kept, 48000/48000 lost\n", control
    print("wine resampler time base passed: times survive at 48/48, 44.1/48 and 96/192 kHz, an hour in and before "
          "zero, no time stays no time; the control without 1067 loses every time at 48/48 kHz")


if __name__ == "__main__":
    main()
