/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef ZG_MIC_H
#define ZG_MIC_H

#include <stdbool.h>

/* Reads the phone's microphone into a pipe, in a thread of its own, until the
 * process ends: 48000 Hz, mono, signed 16 bit, little endian. The microphone
 * is not opened until mic_set(true), and is let go at mic_set(false). */
bool mic_start(int pipe_fd);

/* The guest turns it on or off, with "mic on" or "mic off" in its control
 * pipe. Off at the start: Android shows its microphone indicator while it is
 * open, and nobody should be listened to without asking. */
void mic_set(bool on);

#endif
