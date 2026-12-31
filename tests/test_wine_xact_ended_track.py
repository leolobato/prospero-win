#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Report the properties of an XACT track whose wave has ended (patch 1084).

FACT_INTERNAL_UpdateSound() destroys a track's wave when it ends, but the sound
stays the cue's playing sound until all its tracks have ended.
FACTCue_GetProperties() read the wave's properties without checking for that:
FACTWave_GetProperties() fails on a NULL wave and leaves the structure
unwritten, so the duration was divided by whatever sample rate was on the stack.
Saints Row 2 and Resident Evil 4 (2005) ended on a division by zero there.

The model runs the lines of FACTCue_GetProperties() that the patch changes on a
track with a playing wave, with one that has ended, and without a wave event.
The control runs the lines as they were, and asks for the properties of a NULL
wave. The ended track is asked for the first time after its wave ended, and its
properties were saved by the lines FACT_INTERNAL_UpdateSound() runs; the Wine test the patch adds
(dlls/xactengine3_7/tests/xact3.c) runs the whole path in a real engine."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

from test_wine_media_source_stop import file_text

ROOT = Path(__file__).resolve().parents[1]
FIX = ROOT / "wine/patches/1084-faudio-keep-a-tracks-wave-properties-after-its-wave-ends.patch"

HARNESS = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define FAudio_assert(x) ((void)0) /* as in Wine, which defines NDEBUG */

typedef struct { uint32_t rate, channels, samples; } FACTWave;
typedef struct {
    struct {
        struct { uint32_t nChannels, nSamplesPerSec; } format;
        uint32_t durationInSamples;
    } properties;
} FACTWaveInstanceProperties;
typedef struct { uint32_t duration; uint8_t numChannels; uint32_t loopCount; } FACTTrackProperties;
typedef struct {
    struct { FACTWave *wave; } activeWave;
    FACTWaveInstanceProperties waveProps;
    const uint32_t *waveEvt;
} FACTTrackInstance;
typedef struct { FACTTrackInstance *tracks; } FACTSoundInstance;

static unsigned int null_waves;

static uint32_t FACTWave_GetProperties(FACTWave *wave, FACTWaveInstanceProperties *props)
{
    if (!wave) { null_waves++; return 1; }
    props->properties.format.nChannels = wave->channels;
    props->properties.format.nSamplesPerSec = wave->rate;
    props->properties.durationInSamples = wave->samples;
    return 0;
}

static void get_properties(FACTTrackInstance *track, FACTTrackProperties *track_props)
{
    /* Stands for the stack the old code read; not zero, so the control can divide. */
    FACTWaveInstanceProperties waveProps = {{{7, 1}, 5}};
    unsigned int i;

    (void)waveProps;
    for (i = 0; i < 1; i++)
    {
/*BODY*/
        track_props->loopCount = *track->waveEvt; /* the function goes on to read the event */
    }
}

static void end_wave(FACTSoundInstance *sound)
{
    unsigned int i = 0;

/*SAVE*/
    memset(sound->tracks[i].activeWave.wave, 0xff, sizeof(FACTWave)); /* FACTWave_Destroy */
    sound->tracks[i].activeWave.wave = NULL;
}

int main(void)
{
    static const uint32_t event = 3;
    FACTWave wave = {.rate = 48000, .channels = 2, .samples = 24000};
    FACTTrackInstance track = {.activeWave = {&wave}, .waveEvt = &event};
    FACTTrackProperties props = {0};

    get_properties(&track, &props);
    assert(props.duration == 500 && props.numChannels == 2 && !null_waves);

    /* The wave of a track nobody asked about ends. */
    memset(&track.waveProps, 0, sizeof(track.waveProps));
    end_wave(&(FACTSoundInstance){&track});
    memset(&props, 0, sizeof(props));
    get_properties(&track, &props);
    if (null_waves)
    {
        printf("control: duration %u, %u channels\n", props.duration, props.numChannels);
        return 0;
    }
    assert(props.duration == 500 && props.numChannels == 2);

    /* No wave event: nothing to report, and nothing to divide by. */
    memset(&track, 0, sizeof(track));
    memset(&props, 0, sizeof(props));
    get_properties(&track, &props);
    assert(!props.duration && !props.numChannels && !props.loopCount && !null_waves);

    /* A bank that gives a wave no sample rate. */
    wave = (FACTWave){.rate = 0, .channels = 2, .samples = 24000};
    track.activeWave.wave = &wave;
    track.waveEvt = &event;
    get_properties(&track, &props);
    assert(!props.duration && props.numChannels == 2);
    puts("fixed");
    return 0;
}
'''


def body(text):
    start = text.index("FACTTrackInstance *track = &pCue->playingSound->tracks[i];")
    start = text.index("\n", start) + 1
    end = text.index("format.nChannels;", start)
    return text[start:text.index("\n", end)]


def save(text):
    """What FACT_INTERNAL_UpdateSound() does with a stopped wave before it destroys it."""
    start = text.index("{", text.index("if (waveState & FACT_STATE_STOPPED)")) + 1
    return text[start:text.index("FACTWave_Destroy(", start)]


def run(folder, name, code, save_code):
    source = folder / f"{name}.c"
    source.write_text(HARNESS.replace("/*BODY*/", code).replace("/*SAVE*/", save_code))
    command = shlex.split(os.environ.get("CC", "cc")) + shlex.split(os.environ.get("CFLAGS", "-O2"))
    # -UNDEBUG: the checks are asserts, and inherited flags must not turn them off.
    command += ["-std=gnu11", "-UNDEBUG", "-Wno-unused-parameter", str(source), "-o", str(folder / name)]
    subprocess.run(command, check=True)
    return subprocess.run([str(folder / name)], check=True, capture_output=True, text=True, timeout=30).stdout


def main():
    patch = FIX.read_text()
    fact = "libs/faudio/src/FACT.c"
    internal = file_text(patch, "libs/faudio/src/FACT_internal.c", "+")

    for line in ("FAudio_zero(&track->waveProps, sizeof(track->waveProps));",
                 "track->waveEvt = NULL;", "track->waveEvtInst = NULL;"):
        assert line in internal, line
    do_work = file_text(patch, fact, "+")
    assert do_work.index("waveEvtInst != NULL") < do_work.index("waveEvtInst->loopCount > 0")

    with tempfile.TemporaryDirectory() as directory:
        folder = Path(directory)
        fixed = run(folder, "ended-track", body(file_text(patch, fact, "+")), save(internal))
        assert fixed == "fixed\n", fixed
        control = run(folder, "ended-track-control", body(file_text(patch, fact, "-")),
                      save(file_text(patch, "libs/faudio/src/FACT_internal.c", "-")))
        assert control == "control: duration 5000, 7 channels\n", control
    print("wine xact ended track passed: a track whose wave ended keeps its wave's duration and channels, one without "
          "a wave event reports none; the control without 1084 reads properties nobody wrote")


main()
