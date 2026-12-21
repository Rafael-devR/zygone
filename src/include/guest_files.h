/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef ZG_GUEST_FILES_H
#define ZG_GUEST_FILES_H

/* What a guest finds inside its own root. */
#define GUEST_DIR "/run/zygone"
#define GUEST_SOCKET GUEST_DIR "/wayland-0"
#define GUEST_SPEAKER GUEST_DIR "/speaker"
#define GUEST_MIC GUEST_DIR "/mic"         /* the phone's microphone */
#define GUEST_CONTROL GUEST_DIR "/control" /* settings, a line each */
#define GUEST_ENV GUEST_DIR "/env"

/* How much sound waits in the speaker's pipe: 43 ms of it. With the 64 KiB that
 * a pipe has by itself it would be 341. */
#define SPEAKER_PIPE_BYTES 8192

/* The microphone's pipe: 48000 Hz, mono, signed 16 bit, little endian. 85 ms
 * of it can wait. Older sound is dropped, so a reader that is slow hears
 * the present. */
#define MIC_PIPE_BYTES 8192

#endif
