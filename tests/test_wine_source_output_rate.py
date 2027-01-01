#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Send an XAudio2 source with an effect to a submix of its own rate (patch 1086).

A source created with an empty send list got the mastering voice's rate, 48000
Hz. FAudio refuses to change the rate of a voice with effects, so sending a
44100 Hz source to a 44100 Hz submix failed afterwards and it was never heard:
Metro 2033 creates all its positional sounds, the characters' voices among
them, that way.

The model runs the lines of FAudio_INTERNAL_VoiceOutputFrequency() that the
patch changes around the refusal the function already had. The expected results
are those of Microsoft's XAudio2 2.6 and 2.7. The control runs the lines as
they were. The Wine test the patch adds (dlls/xaudio2_7/tests/xaudio2.c) makes
the same calls on a real engine."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

from test_wine_media_source_stop import file_text

ROOT = Path(__file__).resolve().parents[1]
FIX = ROOT / "wine/patches/1086-faudio-run-a-source-without-sends-at-its-own-rate.patch"
INTERNAL = "libs/faudio/src/FAudio_internal.c"

HARNESS = r'''
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

#define FAudio_assert assert
#define LOG_FUNC_EXIT(x)
#define FAUDIO_E_INVALID_CALL 0x88960001u
enum { FAUDIO_VOICE_SOURCE, FAUDIO_VOICE_SUBMIX, FAUDIO_VOICE_MASTER };

typedef struct FAudioVoice FAudioVoice;
typedef struct { FAudioVoice *pOutputVoice; } FAudioSendDescriptor;
typedef struct { uint32_t SendCount; FAudioSendDescriptor *pSends; } FAudioVoiceSends;
typedef struct { uint8_t version; uint32_t updateSize; FAudioVoice *master; } FAudio;
struct FAudioVoice {
    FAudio *audio;
    int type;
    struct { uint32_t count; } effects;
    struct { uint32_t inputSampleRate; } master, mix;
    struct {
        uint32_t resampleSamples, outputRate;
        float resampleFreq;
        struct { uint32_t nSamplesPerSec; } *format;
    } src;
};

static uint32_t output_rate(FAudioVoice *voice, const FAudioVoiceSends *pSendList)
{
    uint32_t outSampleRate, newResampleSamples;

/*RATE*/
    else
    {
        FAudioVoice *out = pSendList->pSends[0].pOutputVoice;
        outSampleRate = out->type == FAUDIO_VOICE_MASTER ? out->master.inputSampleRate : out->mix.inputSampleRate;
    }
    newResampleSamples = (uint32_t)ceil(voice->audio->updateSize * (double)outSampleRate /
                                        (double)voice->audio->master->master.inputSampleRate);
    {
        if (voice->src.resampleSamples != 0 && newResampleSamples != voice->src.resampleSamples &&
            voice->effects.count > 0)
        {
/*STORE*/
    return 0;
}

int main(void)
{
    struct { uint32_t nSamplesPerSec; } format = {44100};
    FAudio audio = {.version = 6, .updateSize = 480};
    FAudioVoice master = {.audio = &audio, .type = FAUDIO_VOICE_MASTER, .master = {48000}};
    FAudioVoice submix = {.audio = &audio, .type = FAUDIO_VOICE_SUBMIX, .mix = {44100}};
    FAudioVoice slow = {.audio = &audio, .type = FAUDIO_VOICE_SUBMIX, .mix = {20000}};
    FAudioSendDescriptor to_submix = {&submix}, to_slow = {&slow};
    const FAudioVoiceSends none = {0}, sends = {1, &to_submix}, slow_sends = {1, &to_slow};
    FAudioVoice source;

    audio.master = &master;
#define NEW_SOURCE(list, effect_count) \
    source = (FAudioVoice){.audio = &audio, .type = FAUDIO_VOICE_SOURCE, .src = {.format = (void *)&format}}; \
    assert(!output_rate(&source, list)); \
    source.effects.count = effect_count

    NEW_SOURCE(&none, 1);
    if (output_rate(&source, &sends))
    {
        puts("control: refused");
        return 0;
    }
    assert(source.src.resampleSamples == 441 && source.src.outputRate == 44100);

    /* It keeps its rate without sends, and its effects to that rate. */
    source.src.resampleFreq = 44100;
    assert(!output_rate(&source, &none) && source.src.resampleFreq == 44100);
    assert(output_rate(&source, &slow_sends) == FAUDIO_E_INVALID_CALL);
    assert(source.src.resampleSamples == 441 && source.src.outputRate == 44100);

    /* No list is the mastering voice, and a voice that had its rate keeps it. */
    NEW_SOURCE(NULL, 1);
    assert(source.src.outputRate == 48000);
    assert(!output_rate(&source, &none) && source.src.outputRate == 48000);
    assert(output_rate(&source, &sends) == FAUDIO_E_INVALID_CALL);

    /* Without effects any rate will do, and the mixer calculates its step again. */
    NEW_SOURCE(&none, 0);
    source.src.resampleFreq = 44100;
    assert(!output_rate(&source, &slow_sends));
    assert(source.src.outputRate == 20000 && source.src.resampleSamples == 200 && !source.src.resampleFreq);

    /* XAudio2 2.8 and later: as before. */
    audio.version = 8;
    NEW_SOURCE(&none, 1);
    assert(source.src.outputRate == 48000 && source.src.resampleSamples == 480);
    puts("fixed");
    return 0;
}
'''


def between(text, start, end):
    begin = text.index(start)
    return text[begin:text.index(end, begin) + len(end)]


def rate(text, condition):
    """The branches for a voice without sends."""
    return between(text, condition, "outSampleRate = voice->audio->master->master.inputSampleRate;\n\t}\n")


def store(text):
    """What a source does with its new rate, from the refusal on."""
    return between(text, "\t\t\treturn FAUDIO_E_INVALID_CALL;\n", "\n\t}\n")


def run(folder, name, rate_code, store_code):
    source = folder / f"{name}.c"
    source.write_text(HARNESS.replace("/*RATE*/", rate_code).replace("/*STORE*/", store_code))
    command = shlex.split(os.environ.get("CC", "cc")) + shlex.split(os.environ.get("CFLAGS", "-O2"))
    # -UNDEBUG: the checks are asserts, and inherited flags must not turn them off.
    command += ["-std=gnu11", "-UNDEBUG", "-Wno-unused-parameter", str(source), "-o", str(folder / name), "-lm"]
    subprocess.run(command, check=True)
    return subprocess.run([str(folder / name)], check=True, capture_output=True, text=True, timeout=30).stdout


def main():
    patch = FIX.read_text()
    new, old = file_text(patch, INTERNAL, "+"), file_text(patch, INTERNAL, "-")
    # The mixer's step comes from the rate the voice keeps.
    assert "(double) voice->src.outputRate\n" in new and "voice->sends.pSends->pOutputVoice;" not in new

    # A rate that isn't a whole number of samples per pass needs room for the rounding.
    assert new.index("resize_decoded_audio_buffer(") < new.index("FAudio_INTERNAL_DecodeBuffers(voice, &toDecode);")

    with tempfile.TemporaryDirectory() as directory:
        folder = Path(directory)
        fixed = run(folder, "output-rate", rate(new, "\tif (\tvoice->audio->version <= 7 &&"), store(new))
        assert fixed == "fixed\n", fixed
        control = run(folder, "output-rate-control", rate(old, "\tif ((pSendList == NULL) ||"), store(old))
        assert control == "control: refused\n", control
    print("wine source output rate passed: a 44100 Hz source with an effect and no sends can be sent to a 44100 Hz "
          "submix on a 48000 Hz device; the control without 1086 refuses it")


main()
