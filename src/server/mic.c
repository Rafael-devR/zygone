/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "mic.h"

#include "../include/guest_files.h"

#include <aaudio/AAudio.h>
#include <android/log.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "zygone", __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "zygone", __VA_ARGS__)

#define RATE 48000
#define FRAME 2            /* bytes: mono, 16 bits */
#define CHUNK_FRAMES 480   /* 10 ms */
#define READ_NS 50000000LL /* so that "off" is noticed within 50 ms */
#define RETRY_SECONDS 2
#define MAX_FAILURES 2 /* then the microphone turns itself off */

static atomic_bool wanted;
static atomic_int failures; /* since the last "mic on" */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;

static AAudioStream *open_stream(void) {
  AAudioStreamBuilder *builder;
  AAudioStream *stream = NULL;
  if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK)
    return NULL;
  AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_INPUT);
  AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);
  AAudioStreamBuilder_setChannelCount(builder, 1);
  AAudioStreamBuilder_setSampleRate(builder, RATE);
  /* What a person says into the phone: the same as a voice call or a dictation
   * app asks for. */
  AAudioStreamBuilder_setInputPreset(builder,
                                     AAUDIO_INPUT_PRESET_VOICE_RECOGNITION);
  aaudio_result_t result = AAudioStreamBuilder_openStream(builder, &stream);
  AAudioStreamBuilder_delete(builder);
  if (result == AAUDIO_OK)
    result = AAudioStream_requestStart(stream);
  if (result != AAUDIO_OK) {
    LOGE("no microphone: %s", AAudio_convertResultToText(result));
    if (stream)
      AAudioStream_close(stream);
    return NULL;
  }
  LOGI("microphone on");
  return stream;
}

/* Writes what was read. A pipe that is full, because nobody reads it or reads
 * slowly, loses it: the present matters, not the past. */
static void put(int fd, const char *bytes, size_t size) {
  while (size > 0) {
    const ssize_t done = write(fd, bytes, size);
    if (done < 0 && errno == EINTR)
      continue;
    if (done <= 0)
      return;
    bytes += done;
    size -= (size_t)done;
  }
}

/* A recording that audioserver cannot serve makes it abort, and a loop of
 * aborts is what Android answers with a rollback. So it is tried twice
 * and then let go until the guest asks again. */
static void give_up_after_failure(void) {
  if (atomic_fetch_add(&failures, 1) + 1 >= MAX_FAILURES) {
    LOGE("microphone off: %d failures in a row, ask again with mic on",
         MAX_FAILURES);
    atomic_store(&wanted, false);
  }
}

static long long now_ms(void) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return now.tv_sec * 1000LL + now.tv_nsec / 1000000;
}

/* Once a second, while it records: what came, so that a microphone that is
 * open and silent can be told from one that gives nothing at all. */
static void report(AAudioStream *stream, long long *since, long *frames,
                   long *empty, int *peak) {
  const long long now = now_ms();
  if (now - *since < 1000)
    return;
  LOGI("microphone: %ld frames, %ld empty reads, peak %d, %s", *frames, *empty,
       *peak, AAudio_convertStreamStateToText(AAudioStream_getState(stream)));
  *since = now;
  *frames = *empty = 0;
  *peak = 0;
}

static void *record(void *data) {
  const int fd = (int)(intptr_t)data;
  char bytes[CHUNK_FRAMES * FRAME];
  AAudioStream *stream = NULL;
  long long since = now_ms();
  long frames_seen = 0, empty = 0;
  int peak = 0;
  for (;;) {
    if (!atomic_load(&wanted)) {
      if (stream) {
        AAudioStream_close(stream);
        stream = NULL;
        LOGI("microphone off");
      }
      pthread_mutex_lock(&lock);
      while (!atomic_load(&wanted))
        pthread_cond_wait(&changed, &lock);
      pthread_mutex_unlock(&lock);
      continue;
    }
    if (!stream && !(stream = open_stream())) {
      give_up_after_failure();
      sleep(RETRY_SECONDS); /* a call, or a headset that comes: try again */
      continue;
    }
    const int32_t frames =
        AAudioStream_read(stream, bytes, CHUNK_FRAMES, READ_NS);
    if (frames < 0) { /* the device went away: the next one is opened */
      AAudioStream_close(stream);
      stream = NULL;
      give_up_after_failure();
      continue;
    }
    if (frames > 0) {
      const int16_t *samples = (const int16_t *)bytes;
      for (int i = 0; i < frames; i++) {
        const int level = samples[i] < 0 ? -samples[i] : samples[i];
        if (level > peak)
          peak = level;
      }
      frames_seen += frames;
      put(fd, bytes, (size_t)frames * FRAME);
    } else {
      empty++;
    }
    report(stream, &since, &frames_seen, &empty, &peak);
  }
  return NULL;
}

void mic_set(bool on) {
  pthread_mutex_lock(&lock);
  if (on)
    atomic_store(&failures, 0);
  atomic_store(&wanted, on);
  pthread_cond_broadcast(&changed);
  pthread_mutex_unlock(&lock);
}

bool mic_start(int pipe_fd) {
  pthread_t thread;
  if (pipe_fd < 0 || fcntl(pipe_fd, F_GETFL) < 0)
    return false;
  if (pthread_create(&thread, NULL, record, (void *)(intptr_t)pipe_fd) != 0)
    return false;
  pthread_detach(thread);
  return true;
}
