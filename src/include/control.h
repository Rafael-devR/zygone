/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef ZG_CONTROL_H
#define ZG_CONTROL_H

#include <stdint.h>

/* Between zygone, which is root, and its screen process, which is not. A
 * SOCK_SEQPACKET pair: either side ending ends the other.
 *
 * The screen sends one SCREEN_PICTURE when a guest has something to show.
 * zygone answers with CONTROL_SHOW once the panel is ours, and sends the others
 * after that. CONTROL_GPU can come any time, as the answer to SCREEN_GPU, and
 * so can the settings, MOUSE to ZOOM: a command or the guest may change them.
 */
enum screen_type {
  SCREEN_PICTURE,
  SCREEN_GPU,     /* this guest program draws with the GPU */
  SCREEN_ACTIVE,  /* a frame or a touch, at most every ACTIVE_MS */
  SCREEN_SETTING, /* the guest asked for one through its control pipe */
  SCREEN_LEAVE,   /* "Back to Android" in the menu */
};

/* InputDispatcher pokes the power HAL no more often for Android's own touches.
 */
#define ACTIVE_MS 100

/* What zygone mouse takes, in percent. */
#define MOUSE_LEAST 10
#define MOUSE_MOST 1000

/* What zygone scale takes, in percent. */
#define ZOOM_LEAST 50
#define ZOOM_MOST 300

struct screen_message {
  int32_t type;
  int32_t pid;     /* GPU */
  int32_t setting; /* SETTING: CONTROL_MOUSE, _TOUCHPAD, _TURN, _ZOOM,
                      _BUTTON or _CUTOUT, from the control pipe or the menu */
  int32_t value;   /* SETTING: in that one's own field's range */
};

enum control_type {
  CONTROL_SHOW,   /* with the touchscreen's descriptor, if any */
  CONTROL_DEVICE, /* with the descriptor of a keyboard or a mouse */
  CONTROL_SLEEP,  /* the panel goes off */
  CONTROL_WAKE,
  CONTROL_MOUSE,      /* a new speed */
  CONTROL_VOLUME,     /* a tap of Volume Up or Down for the guest */
  CONTROL_GPU,        /* with that program's own descriptor of the GPU */
  CONTROL_TOUCHPAD,   /* the touchscreen moves the mouse, or is one again */
  CONTROL_TURN,       /* the picture turns on the glass */
  CONTROL_ZOOM,       /* the picture is shown larger or smaller */
  CONTROL_BUTTON,     /* where the menu's button was put */
  CONTROL_HIDE,       /* Android's UI shows again; the guest stays, still. SHOW
                         brings it back */
  CONTROL_PIN,        /* Android's media volume on the speaker held at its top,
                         or put back */
  CONTROL_CUTOUT,     /* the picture goes under the camera too, or not */
  CONTROL_BRIGHTNESS, /* never sent: a setting the screen process makes
                         itself, in percent */
  CONTROL_MIC,        /* never sent: the screen process turns the microphone
                         on or off by itself, 1 or 0 */
};

struct control_message {
  int32_t type;
  int32_t backlight; /* SHOW, WAKE: 0 to 255, or -1 to leave it alone */
  int32_t touch_max_x, touch_max_y; /* SHOW */
  int32_t touch_pressure;           /* SHOW: it has ABS_MT_PRESSURE */
  int32_t keyboard, mouse;          /* DEVICE: which of them it is */
  int32_t speed;                    /* MOUSE: in percent */
  int32_t louder;                   /* VOLUME: 1 or -1 */
  int32_t pin;                      /* PIN: 1 to hold it, 0 to put it back */
  int32_t cutout;                   /* CUTOUT: 1 under the camera too, or 0 */
  int32_t pid;                      /* GPU */
  int32_t touchpad;                 /* TOUCHPAD: 1 or 0 */
  int32_t turn;                     /* TURN: 0, 90, 180 or 270, clockwise */
  int32_t zoom;                     /* ZOOM: percent, ZOOM_LEAST to ZOOM_MOST */
  int32_t
      button; /* BUTTON: how far down, 0 to 999, and 1000 more on the right */
};

#endif
