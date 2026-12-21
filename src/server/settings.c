/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
/* The guest's control pipe: one line, one setting, as `zygone` takes them on
 * the phone. Anybody in the guest may write anything into it, so what is not
 * exactly a setting is dropped whole. */
#include "../include/control.h"
#include "internal.h"

#include <errno.h>
#include <string.h>
#include <unistd.h>

/* Read at once. A guest that writes a megabyte gets it read a piece each time
 * round the loop, between its own and everybody else's requests. */
#define CHUNK 1024

/* Digits only, at most four: no sign, no space, nothing to overflow. */
static bool number(const char *text, int least, int most, int *value) {
  int n = 0;
  const size_t digits = strspn(text, "0123456789");
  if (digits == 0 || digits > 4 || text[digits])
    return false;
  for (size_t i = 0; i < digits; i++)
    n = n * 10 + (text[i] - '0');
  *value = n;
  return n >= least && n <= most;
}

static void apply(struct server *server, const char *line) {
  int kind = -1, value = 0;
  if (!strcmp(line, "touchpad on") || !strcmp(line, "touchpad off")) {
    kind = CONTROL_TOUCHPAD;
    value = !strcmp(line, "touchpad on");
  } else if (!strncmp(line, "mouse ", 6) &&
             number(line + 6, MOUSE_LEAST, MOUSE_MOST, &value)) {
    kind = CONTROL_MOUSE;
  } else if (!strncmp(line, "rotate ", 7) && number(line + 7, 0, 270, &value) &&
             value % 90 == 0) {
    kind = CONTROL_TURN;
  } else if (!strncmp(line, "scale ", 6) &&
             number(line + 6, ZOOM_LEAST, ZOOM_MOST, &value)) {
    kind = CONTROL_ZOOM;
  } else if (!strncmp(line, "brightness ", 11) &&
             number(line + 11, 1, 100, &value)) {
    kind = CONTROL_BRIGHTNESS;
  } else if (!strcmp(line, "cutout on") || !strcmp(line, "cutout off")) {
    kind = CONTROL_CUTOUT;
    value = !strcmp(line, "cutout on");
  } else if (!strcmp(line, "mic on") || !strcmp(line, "mic off")) {
    kind = CONTROL_MIC;
    value = !strcmp(line, "mic on");
  }
  if (kind >= 0 && server->events.setting)
    server->events.setting(server->events.data, kind, value);
}

static int readable(int fd, uint32_t mask, void *data) {
  (void)mask;
  struct server *server = data;
  char bytes[CHUNK];
  const ssize_t size = read(fd, bytes, sizeof(bytes));
  if (size < 0 && (errno == EAGAIN || errno == EINTR))
    return 0;
  /* No end comes, the pipe is open for writing here too. So this is an error,
   * and it would wake the loop for ever. */
  if (size <= 0) {
    wl_event_source_remove(server->settings);
    server->settings = NULL;
    return 0;
  }
  for (ssize_t i = 0; i < size; i++) {
    if (bytes[i] == '\n') {
      server->setting[server->setting_used] = '\0';
      if (!server->setting_bad)
        apply(server, server->setting);
      server->setting_used = 0;
      server->setting_bad = false;
    } else if (bytes[i] == '\0' ||
               server->setting_used == sizeof(server->setting) - 1) {
      server->setting_bad = true;
    } else {
      server->setting[server->setting_used++] = bytes[i];
    }
  }
  return 0;
}

void server_settings(struct server *server, int fd) {
  server->settings = wl_event_loop_add_fd(server->loop, fd, WL_EVENT_READABLE,
                                          readable, server);
}
