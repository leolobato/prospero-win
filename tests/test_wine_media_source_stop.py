#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Stop a winegstreamer media source while a sample request waits (patch 1068).

The media source runs its commands one at a time, and a sample request waits
in wg_parser_stream_get_buffer() until its stream has a buffer. The streams of
a file share one streaming thread: when the session stops reading one stream,
the streaming thread blocks on that stream's full slot, and a request for the
other stream waits for data that never comes. A game that closed a movie in the
middle of playback never got MESessionClosed, because the stop command stayed
queued behind that request and MESourceStopped never came.

The model runs the patched functions themselves (wg_parser_stream_disable,
wait_parser_stream_buffer, wait_on_sample, source_async_commands_Invoke and
media_source_Stop, taken from the patch's whole-function hunks) on real
threads: a streaming thread pushing an interleaved file, a command worker, and
the caller of Stop(). With the patch the stop runs, the waiting request is
dropped without an end of stream, and a stream that really ends still sends
one. The control builds the same functions as they were before the patch, and
its stop stays stuck behind the request.

media_source.c and wg_parser.c are stock Wine files, so the functions are taken
from the patch, without a Wine checkout."""
from pathlib import Path
import os
import re
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
FIX = ROOT / "wine/patches/1068-winegstreamer-let-a-media-source-stop-wake-waiting-sample-requests.patch"

PARSER_FUNCTIONS = (
    "static NTSTATUS wg_parser_stream_disable(void *args)",
    "static GstBuffer *wait_parser_stream_buffer(struct wg_parser *parser, struct wg_parser_stream *stream)",
)
SOURCE_FUNCTIONS = (
    "static HRESULT wait_on_sample(struct media_stream *stream, IUnknown *token)",
    "static HRESULT WINAPI source_async_commands_Invoke(IMFAsyncCallback *iface, IMFAsyncResult *result)",
    "static HRESULT WINAPI media_source_Stop(IMFMediaSource *iface)",
)


def file_text(patch, name, side):
    """The lines of one file's hunks, as they read after (side '+') or before ('-') the patch."""
    section = patch[patch.index(f"diff --git a/{name} "):]
    nxt = section.find("\ndiff --git ", 1)
    section = section if nxt < 0 else section[:nxt]
    keep = (" ", side)
    return "\n".join(line[1:] for line in section.splitlines()
                     if line[:1] in keep and not line.startswith(("+++", "---")))


def function(text, signature):
    match = re.search(r"^" + re.escape(signature), text, re.M)
    assert match, signature
    end = text.index("\n{", match.start()) + 2
    depth = 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[match.start():end]


HARNESS = r'''
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef int HRESULT;
typedef int NTSTATUS;
typedef unsigned int DWORD;
typedef int BOOL;
#define WINAPI
#define S_OK ((HRESULT)0)
#define S_FALSE ((HRESULT)1)
#define E_FAIL ((HRESULT)0x80004005u)
#define MF_E_SHUTDOWN ((HRESULT)0xc00d3e85u)
#define SUCCEEDED(hr) ((HRESULT)(hr) >= 0)
#define FAILED(hr) ((HRESULT)(hr) < 0)
#define TRACE(...) ((void)0)
#define WARN(...) ((void)0)

/* the unix side: one parser, its streams and the slot each stream fills */
typedef struct buffer { int stream, index; } GstBuffer;
struct wg_parser { pthread_mutex_t mutex; };
struct wg_parser_stream
{
    struct wg_parser *parser;
    pthread_cond_t event_cond, event_empty_cond;
    bool enabled, flushing, eos;
    GstBuffer *buffer;
    void *desired_caps;
};
typedef struct wg_parser_stream *wg_parser_stream_t;
static struct wg_parser_stream *get_stream(wg_parser_stream_t stream) { return stream; }
#define gst_caps_replace(caps, value) ((void)(*(caps) = (value)))
#define wg_parser_stream_disable unix_wg_parser_stream_disable
/*PARSER*/
#undef wg_parser_stream_disable

/* sink_chain_cb: the streaming thread fills a stream's slot and waits while it is full */
static void sink_chain(struct wg_parser_stream *stream, GstBuffer *buffer)
{
    struct wg_parser *parser = stream->parser;

    pthread_mutex_lock(&parser->mutex);
    while (stream->enabled && !stream->flushing && stream->buffer)
        pthread_cond_wait(&stream->event_empty_cond, &parser->mutex);
    if (!stream->enabled)
    {
        pthread_mutex_unlock(&parser->mutex);
        free(buffer);
        return;
    }
    stream->buffer = buffer;
    pthread_mutex_unlock(&parser->mutex);
    pthread_cond_signal(&stream->event_cond);
}

static void sink_eos(struct wg_parser_stream *stream)
{
    pthread_mutex_lock(&stream->parser->mutex);
    stream->eos = true;
    pthread_mutex_unlock(&stream->parser->mutex);
    pthread_cond_signal(&stream->event_cond);
}

/* the PE side's calls into the unix side */
struct wg_parser_buffer { int stream, index; };
static void wg_parser_stream_disable(wg_parser_stream_t stream) { unix_wg_parser_stream_disable(&stream); }
static bool wg_parser_stream_get_buffer(struct wg_parser *parser, struct wg_parser_stream *stream,
        struct wg_parser_buffer *out)
{
    GstBuffer *buffer;

    pthread_mutex_lock(&parser->mutex);
    if ((buffer = wait_parser_stream_buffer(parser, stream)))
    {
        out->stream = buffer->stream;
        out->index = buffer->index;
        free(buffer);
        stream->buffer = NULL;
        pthread_cond_signal(&stream->event_empty_cond);
    }
    pthread_mutex_unlock(&parser->mutex);
    return buffer != NULL;
}

/* the PE side: a media source with two streams and a serial command queue */
typedef struct { int dummy; } CRITICAL_SECTION;
static pthread_mutex_t source_cs = PTHREAD_MUTEX_INITIALIZER;
static void EnterCriticalSection(CRITICAL_SECTION *cs) { (void)cs; pthread_mutex_lock(&source_cs); }
static void LeaveCriticalSection(CRITICAL_SECTION *cs) { (void)cs; pthread_mutex_unlock(&source_cs); }

enum source_async_op { SOURCE_ASYNC_START, SOURCE_ASYNC_PAUSE, SOURCE_ASYNC_STOP, SOURCE_ASYNC_REQUEST_SAMPLE };
typedef struct { int unused; } IMFPresentationDescriptor;
typedef struct { int unused; } GUID;
typedef struct { int vt; } PROPVARIANT;
typedef struct unknown IUnknown;
struct media_stream;
struct source_async_command
{
    enum source_async_op op;
    union
    {
        struct { IMFPresentationDescriptor *descriptor; GUID format; PROPVARIANT position; } start;
        struct { struct media_stream *stream; IUnknown *token; } request_sample;
    } u;
};
struct unknown { struct source_async_command command; struct unknown *next; int refs; };
typedef struct { int unused; } IMFAsyncCallback;
typedef struct { IUnknown *state; } IMFAsyncResult;
typedef struct { int unused; } IMFMediaSource;

struct media_stream
{
    IMFMediaSource *media_source;
    wg_parser_stream_t wg_stream;
    int samples, eos_events;
};
struct media_source
{
    IMFMediaSource IMFMediaSource_iface;
    IMFAsyncCallback async_commands_callback;
    unsigned int async_commands_queue;
    CRITICAL_SECTION cs;
    struct wg_parser *wg_parser;
    struct media_stream **streams;
    unsigned int stream_count;
    enum { SOURCE_OPENING, SOURCE_STOPPED, SOURCE_PAUSED, SOURCE_RUNNING, SOURCE_SHUTDOWN } state;
    unsigned int pending_stops;
};
static struct media_source the_source;
static struct media_source *impl_from_IMFMediaSource(IMFMediaSource *iface) { (void)iface; return &the_source; }
static struct media_source *impl_from_async_commands_callback_IMFAsyncCallback(IMFAsyncCallback *iface)
{ (void)iface; return &the_source; }
static struct source_async_command *impl_from_async_command_IUnknown(IUnknown *iface) { return &iface->command; }
static void IUnknown_AddRef(IUnknown *iface) { __atomic_add_fetch(&iface->refs, 1, __ATOMIC_SEQ_CST); }
static void IUnknown_Release(IUnknown *iface)
{
    if (iface && !__atomic_sub_fetch(&iface->refs, 1, __ATOMIC_SEQ_CST)) free(iface);
}
static HRESULT IMFAsyncResult_GetState(IMFAsyncResult *result, IUnknown **state)
{
    IUnknown_AddRef(*state = result->state);
    return S_OK;
}

static bool stream_get_buffer(struct media_stream *stream, struct wg_parser_buffer *buffer)
{
    struct media_source *source = impl_from_IMFMediaSource(stream->media_source);
    bool ret;

    LeaveCriticalSection(&source->cs);
    ret = wg_parser_stream_get_buffer(source->wg_parser, stream->wg_stream, buffer);
    EnterCriticalSection(&source->cs);
    return ret;
}
static HRESULT media_stream_send_sample(struct media_stream *stream, const struct wg_parser_buffer *buffer,
        IUnknown *token)
{
    (void)buffer; (void)token;
    stream->samples++;
    return S_OK;
}
static HRESULT media_stream_send_eos(struct media_source *source, struct media_stream *stream)
{
    (void)source;
    stream->eos_events++;
    return S_OK;
}
static int stops_run;
static int starts_run;
static HRESULT media_source_start(struct media_source *source, IMFPresentationDescriptor *descriptor,
        GUID *format, PROPVARIANT *position)
{
    (void)descriptor; (void)format; (void)position;
    /* like the real start, it enables the selected streams again */
    for (unsigned int i = 0; i < source->stream_count; i++)
    {
        struct wg_parser_stream *stream = source->streams[i]->wg_stream;
        pthread_mutex_lock(&stream->parser->mutex);
        stream->enabled = true;
        pthread_mutex_unlock(&stream->parser->mutex);
    }
    source->state = SOURCE_RUNNING;
    starts_run++;
    return S_OK;
}
static HRESULT media_source_pause(struct media_source *source) { (void)source; return E_FAIL; }
static HRESULT media_source_stop(struct media_source *source)
{
    source->state = SOURCE_STOPPED;
    stops_run++;
    return S_OK;
}
static void enqueue_token(struct media_stream *stream, IUnknown *token) { (void)stream; (void)token; }

/* MFPutWorkItem on a serial queue: one worker runs the commands in order. The queue holds a reference. */
static pthread_mutex_t queue_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t queue_cond = PTHREAD_COND_INITIALIZER;
static struct unknown *queue_head, **queue_tail = &queue_head;
static HRESULT source_async_commands_Invoke(IMFAsyncCallback *iface, IMFAsyncResult *result);
static HRESULT MFPutWorkItem(unsigned int queue, IMFAsyncCallback *callback, IUnknown *op)
{
    (void)queue; (void)callback;
    IUnknown_AddRef(op);
    pthread_mutex_lock(&queue_lock);
    op->next = NULL;
    *queue_tail = op;
    queue_tail = &op->next;
    pthread_cond_signal(&queue_cond);
    pthread_mutex_unlock(&queue_lock);
    return S_OK;
}
static HRESULT source_create_async_op(enum source_async_op op, IUnknown **out)
{
    if (!(*out = calloc(1, sizeof(**out)))) return E_FAIL;
    (*out)->command.op = op;
    (*out)->refs = 1;
    return S_OK;
}
static void *worker(void *arg)
{
    (void)arg;
    for (;;)
    {
        IMFAsyncResult result;
        pthread_mutex_lock(&queue_lock);
        while (!queue_head) pthread_cond_wait(&queue_cond, &queue_lock);
        result.state = queue_head;
        if (!(queue_head = queue_head->next)) queue_tail = &queue_head;
        pthread_mutex_unlock(&queue_lock);
        source_async_commands_Invoke(&the_source.async_commands_callback, &result);
        IUnknown_Release(result.state);
    }
    return NULL;
}

/*SOURCE*/

/* the streaming thread: the file interleaves video (stream 1) and audio (stream 0) */
static struct wg_parser parser = {PTHREAD_MUTEX_INITIALIZER};
static struct wg_parser_stream audio, video;
static int file_ends_after = -1;
static void *streaming(void *arg)
{
    (void)arg;
    for (int i = 0; file_ends_after < 0 || i < file_ends_after; i++)
    {
        GstBuffer *v = malloc(sizeof(*v)), *a = malloc(sizeof(*a));
        *v = (GstBuffer){1, i};
        *a = (GstBuffer){0, i};
        sink_chain(&video, v);
        sink_chain(&audio, a);
    }
    sink_eos(&video);
    sink_eos(&audio);
    return NULL;
}

static IUnknown *request(struct media_stream *stream)
{
    IUnknown *op;
    assert(source_create_async_op(SOURCE_ASYNC_REQUEST_SAMPLE, &op) == S_OK);
    op->command.u.request_sample.stream = stream;
    return op;
}

/* Queue a command and drop the caller's reference. */
static void put(IUnknown *op)
{
    MFPutWorkItem(0, NULL, op);
    IUnknown_Release(op);
}

/* Wait up to two seconds for the worker to run a stop. */
static int wait_for_stop(void)
{
    for (int i = 0; i < 200; i++)
    {
        pthread_mutex_lock(&source_cs);
        int done = stops_run;
        pthread_mutex_unlock(&source_cs);
        if (done) return 1;
        usleep(10000);
    }
    return 0;
}

int main(int argc, char **argv)
{
    static struct media_stream audio_stream, video_stream;
    static struct media_stream *streams[2] = {&audio_stream, &video_stream};
    struct wg_parser_stream *wg[2] = {&audio, &video};
    pthread_t thread;

    for (int i = 0; i < 2; i++)
    {
        wg[i]->parser = &parser;
        wg[i]->enabled = true;
        pthread_cond_init(&wg[i]->event_cond, NULL);
        pthread_cond_init(&wg[i]->event_empty_cond, NULL);
        streams[i]->media_source = &the_source.IMFMediaSource_iface;
        streams[i]->wg_stream = wg[i];
    }
    the_source.wg_parser = &parser;
    the_source.streams = streams;
    the_source.stream_count = 2;
    the_source.state = SOURCE_RUNNING;

    if (argc > 1 && !strcmp(argv[1], "eos"))
    {
        /* A stream that really ends still sends its end of stream. */
        file_ends_after = 1;
        assert(!pthread_create(&thread, NULL, streaming, NULL));
        assert(!pthread_create(&thread, NULL, worker, NULL));
        put(request(&video_stream));
        put(request(&audio_stream));
        put(request(&video_stream));
        put(request(&audio_stream));
        for (int i = 0, ends = 0; i < 200 && ends < 2; i++)
        {
            usleep(10000);
            pthread_mutex_lock(&source_cs);
            ends = audio_stream.eos_events + video_stream.eos_events;
            pthread_mutex_unlock(&source_cs);
        }
        pthread_mutex_lock(&source_cs);
        printf("eos: samples %d/%d, ends %d/%d\n", audio_stream.samples, video_stream.samples,
                audio_stream.eos_events, video_stream.eos_events);
        pthread_mutex_unlock(&source_cs);
        return 0;
    }

    /* Playback: the session read one video and two audio samples... */
    assert(!pthread_create(&thread, NULL, streaming, NULL));
    assert(!pthread_create(&thread, NULL, worker, NULL));
    put(request(&video_stream));
    put(request(&audio_stream));
    put(request(&audio_stream));
    /* ...then its video sink stopped asking while an audio request was out:
     * the next video buffer fills the video slot, the streaming thread waits
     * on it, and the audio request waits for audio that comes after it. */
    put(request(&audio_stream));
    usleep(200000);
    pthread_mutex_lock(&source_cs);
    assert(audio_stream.samples == 2 && video_stream.samples == 1);
    pthread_mutex_unlock(&source_cs);

    if (argc > 1 && !strcmp(argv[1], "restart"))
    {
        /* A start queued before the stop enables the streams again: the
         * requests queued between them must not wait behind the stop. */
        IUnknown *start;
        assert(source_create_async_op(SOURCE_ASYNC_START, &start) == S_OK);
        put(start);
        put(request(&audio_stream));
        put(request(&video_stream));
        put(request(&audio_stream));
    }

    /* The game closes the movie: the session stops the source. */
    assert(media_source_Stop(&the_source.IMFMediaSource_iface) == S_OK);
    if (!wait_for_stop())
    {
        printf("control: stop stuck behind the audio request\n");
        return 0;
    }
    pthread_mutex_lock(&source_cs);
    assert(the_source.state == SOURCE_STOPPED && !the_source.pending_stops);
    /* the waiting request was dropped, not ended */
    assert(audio_stream.samples == 2 && !audio_stream.eos_events && !video_stream.eos_events);
    printf("stopped: starts %d, samples %d/%d, ends %d/%d\n", starts_run, audio_stream.samples,
            video_stream.samples, audio_stream.eos_events, video_stream.eos_events);
    pthread_mutex_unlock(&source_cs);
    return 0;
}
'''


def build(folder, name, parser_code, source_code):
    text = HARNESS.replace("/*PARSER*/", parser_code).replace("/*SOURCE*/", source_code)
    (folder / f"{name}.c").write_text(text)
    command = shlex.split(os.environ.get("CC", "cc")) + shlex.split(os.environ.get("CFLAGS", "-O2"))
    # -UNDEBUG: the checks are asserts, and inherited flags must not turn them off.
    command += ["-std=gnu11", "-UNDEBUG", "-pthread", "-Wno-unused-function", "-Wno-unused-parameter"]
    subprocess.run(command + [str(folder / f"{name}.c"), "-o", str(folder / name)], check=True)
    return folder / name


def run(binary, *args):
    # The control leaves its worker stuck: the process ends from main all the same.
    return subprocess.run([str(binary), *args], check=True, capture_output=True, text=True, timeout=30).stdout


def code(patch, side):
    parser = file_text(patch, "dlls/winegstreamer/wg_parser.c", side)
    source = file_text(patch, "dlls/winegstreamer/media_source.c", side)
    return ("\n\n".join(function(parser, f) for f in PARSER_FUNCTIONS),
            "\n\n".join(function(source, f) for f in SOURCE_FUNCTIONS))


def main():
    patch = FIX.read_text()
    with tempfile.TemporaryDirectory() as directory:
        folder = Path(directory)
        fixed = build(folder, "media-source-stop", *code(patch, "+"))
        assert run(fixed) == "stopped: starts 0, samples 2/1, ends 0/0\n", run(fixed)
        for _ in range(20):
            assert run(fixed, "restart") == "stopped: starts 1, samples 2/1, ends 0/0\n", run(fixed, "restart")
        assert run(fixed, "eos") == "eos: samples 1/1, ends 1/1\n", run(fixed, "eos")
        control = build(folder, "media-source-stop-control", *code(patch, "-"))
        assert run(control) == "control: stop stuck behind the audio request\n", run(control)
    print("wine media source stop passed: a stop queued behind a waiting sample request runs, the request is "
          "dropped without an end of stream, as are requests after a start queued before it, a stream that ends still sends one; the control without 1068 "
          "stays stuck")


if __name__ == "__main__":
    main()
