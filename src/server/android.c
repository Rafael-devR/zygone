/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
/* The server inside app_process: draws into a SurfaceFlinger layer that
 * Screen.java made. */
#include "../include/control.h"
#include "layer.h"
#include "mic.h"
#include "server.h"
#include "speaker.h"

#include <android/choreographer.h>
#include <android/log.h>
#include <android/looper.h>
#include <android/native_window_jni.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdarg.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "zygone", __VA_ARGS__)

void server_log(const char *format, ...) {
  va_list args;
  va_start(args, format);
  __android_log_vprint(ANDROID_LOG_INFO, "zygone", format, args);
  va_end(args);
}

struct screen {
  struct panel panel; /* first, so a panel is a screen */
  ANativeWindow *window;
  struct server *server;
  int control_fd;
  JNIEnv *env;
  jclass java;
  jmethodID show, hide, power, pin, touched, brightness;
  long long active_at, touched_at; /* ms */
  bool takeover;                   /* Android's UI is stopped */
};

static uint32_t *lock(struct panel *panel, struct rect *damage, int *stride) {
  struct screen *screen = (struct screen *)panel;
  const int top = panel->top;
  ANativeWindow_Buffer buffer;
  /* Waits for a free buffer, so this also keeps us at the panel's pace.
   * All of it is drawn again: else Android copies the rest from the picture
   * before, and on the Galaxy M14 that costs 22 ms where drawing costs 2. */
  const int error = ANativeWindow_lock(screen->window, &buffer, NULL);
  if (error || buffer.width != panel->width ||
      buffer.height != panel->height + top) {
    LOGE("cannot draw: error %d, buffer %dx%d", error, buffer.width,
         buffer.height);
    return NULL;
  }
  uint32_t *pixels = buffer.bits;
  for (int y = 0; y < top; y++) /* next to the camera it stays black */
    for (int x = 0; x < buffer.width; x++)
      pixels[(size_t)y * (size_t)buffer.stride + (size_t)x] = 0xff000000u;
  *damage = (struct rect){0, 0, panel->width, panel->height};
  *stride = buffer.stride;
  return pixels + (size_t)top * (size_t)buffer.stride;
}

static void post(struct panel *panel) {
  ANativeWindow_unlockAndPost(((struct screen *)panel)->window);
}

static void picture(void *data) {
  const struct screen *screen = data;
  const struct screen_message message = {.type = SCREEN_PICTURE};
  if (send(screen->control_fd, &message, sizeof(message), MSG_NOSIGNAL) < 0)
    server_stop(screen->server);
}

static void gpu_user(void *data, int pid) {
  const struct screen *screen = data;
  const struct screen_message message = {.type = SCREEN_GPU, .pid = pid};
  send(screen->control_fd, &message, sizeof(message), MSG_NOSIGNAL);
}

/* Sets the panel's brightness in percent, or with 0 only reads it, and tells
 * the menu. Java answers 0 when it cannot, and the visit goes on. */
static void brightness(struct screen *screen, int percent) {
  JNIEnv *env = screen->env;
  const jint now = (*env)->CallStaticIntMethod(env, screen->java,
                                               screen->brightness, percent);
  if ((*env)->ExceptionCheck(env)) {
    (*env)->ExceptionDescribe(env);
    (*env)->ExceptionClear(env);
    return;
  }
  server_brightness(screen->server, now);
}

/* zygone keeps it, as its commands would, and sends it back like those. A guest
 * that floods the pipe loses settings here: waiting would stop us reading
 * zygone's answers while zygone waits for us to read them, and zygone stuck
 * there would not hear Volume Down. */
static void setting(void *data, int kind, int value) {
  struct screen *screen = data;
  if (kind == CONTROL_BRIGHTNESS) { /* Android keeps it, or nobody needs to */
    brightness(screen, value);
    return;
  }
  if (kind == CONTROL_MIC) { /* the screen process's own: nobody else asks */
    if (value && screen->takeover) {
      LOGE("no microphone in a takeover: audioserver would abort");
      return;
    }
    mic_set(value != 0);
    return;
  }
  const struct screen_message message = {
      .type = SCREEN_SETTING, .setting = kind, .value = value};
  send(screen->control_fd, &message, sizeof(message),
       MSG_NOSIGNAL | MSG_DONTWAIT);
}

static void leave(void *data) {
  const struct screen *screen = data;
  const struct screen_message message = {.type = SCREEN_LEAVE};
  send(screen->control_fd, &message, sizeof(message),
       MSG_NOSIGNAL | MSG_DONTWAIT);
}

static long long now_ms(void) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return now.tv_sec * 1000LL + now.tv_nsec / 1000000;
}

/* zygone holds the GPU's clock up while these come. Android's own boosts never
 * see the guest. */
static void active(void *data, bool touch) {
  struct screen *screen = data;
  const long long now = now_ms();
  if (now - screen->active_at >= ACTIVE_MS) {
    screen->active_at = now;
    const struct screen_message message = {.type = SCREEN_ACTIVE};
    send(screen->control_fd, &message, sizeof(message), MSG_NOSIGNAL);
  }
  if (touch && now - screen->touched_at >= ACTIVE_MS) {
    screen->touched_at = now;
    (*screen->env)
        ->CallStaticVoidMethod(screen->env, screen->java, screen->touched);
    if ((*screen->env)->ExceptionCheck(screen->env)) { /* Power catches all */
      (*screen->env)->ExceptionDescribe(screen->env);
      (*screen->env)->ExceptionClear(screen->env);
    }
  }
}

/* Calls one of Screen's static methods. Without it nobody could see the panel,
 * so a failure ends the visit. */
static void call(struct screen *screen, jmethodID method, jint value) {
  (*screen->env)
      ->CallStaticVoidMethod(screen->env, screen->java, method, value);
  if ((*screen->env)->ExceptionCheck(screen->env)) {
    (*screen->env)->ExceptionDescribe(screen->env);
    (*screen->env)->ExceptionClear(screen->env);
    server_stop(screen->server);
  }
}

static void control(int control_fd, void *data) {
  struct screen *screen = data;
  struct control_message message;
  struct iovec iov = {&message, sizeof(message)};
  union {
    char bytes[CMSG_SPACE(sizeof(int))];
    struct cmsghdr align;
  } ancillary;
  struct msghdr header = {.msg_iov = &iov,
                          .msg_iovlen = 1,
                          .msg_control = &ancillary,
                          .msg_controllen = sizeof(ancillary)};
  if (recvmsg(control_fd, &header, MSG_CMSG_CLOEXEC) !=
      (ssize_t)sizeof(message)) {
    server_stop(screen->server); /* zygone is gone */
    return;
  }
  int fd = -1;
  const struct cmsghdr *extra = CMSG_FIRSTHDR(&header);
  if (extra && extra->cmsg_level == SOL_SOCKET &&
      extra->cmsg_type == SCM_RIGHTS)
    memcpy(&fd, CMSG_DATA(extra), sizeof(fd));
  switch (message.type) {
  case CONTROL_SHOW:
    if (fd >= 0 &&
        !server_add_touch(screen->server, fd, message.touch_max_x,
                          message.touch_max_y, message.touch_pressure))
      close(fd);
    call(screen, screen->show, message.backlight);
    /* Without Android's UI, audioserver waits for services that are gone,
     * and aborts when something records. Playing is covered by StandIn. */
    screen->takeover = message.backlight >= 0;
    if (screen->takeover)
      mic_set(false);
    brightness(screen, 0);
    server_show(screen->server);
    break;
  case CONTROL_DEVICE:
    if (fd >= 0)
      server_add_device(screen->server, fd, message.keyboard, message.mouse);
    break;
  case CONTROL_MOUSE:
    server_mouse_speed(screen->server, message.speed);
    break;
  case CONTROL_TOUCHPAD:
    server_touchpad(screen->server, message.touchpad != 0);
    break;
  case CONTROL_TURN:
    if (message.turn % 90 == 0 && message.turn >= 0 && message.turn < 360 &&
        message.turn != screen->panel.turn) {
      layer_view(&screen->panel, message.turn, screen->panel.zoom);
      server_resized(screen->server);
    }
    break;
  case CONTROL_ZOOM:
    if (message.zoom >= ZOOM_LEAST && message.zoom <= ZOOM_MOST &&
        message.zoom != screen->panel.zoom) {
      layer_view(&screen->panel, screen->panel.turn, message.zoom);
      server_resized(screen->server);
    }
    break;
  case CONTROL_BUTTON:
    server_menu_place(screen->server, message.button);
    break;
  case CONTROL_CUTOUT:
    if (screen->panel.camera > 0 &&
        (message.cutout != 0) != (screen->panel.top == 0)) {
      panel_camera(&screen->panel, message.cutout != 0);
      layer_view(&screen->panel, screen->panel.turn, screen->panel.zoom);
      server_resized(screen->server);
    }
    break;
  case CONTROL_VOLUME:
    server_volume(screen->server, message.louder > 0);
    break;
  case CONTROL_PIN:
    call(screen, screen->pin, message.pin);
    break;
  case CONTROL_GPU:
    if (fd >= 0)
      server_add_gpu(screen->server, message.pid, fd);
    break;
  case CONTROL_HIDE:
    server_hide(screen->server);
    call(screen, screen->hide, 0);
    screen->takeover = false; /* Android's UI is back */
    break;
  case CONTROL_SLEEP:
    server_sleep(screen->server);
    call(screen, screen->power, -1);
    break;
  case CONTROL_WAKE:
    call(screen, screen->power, message.backlight);
    server_show(screen->server);
    break;
  }
}

/* Android tells a thread that has a looper when a refresh starts, and ours
 * has none: it waits for clients. So one thread only listens for that. */
static AChoreographer *choreographer;
static int vsync_write;

static void refreshed(int64_t time, void *data) {
  (void)time;
  (void)data;
  const char one = 1;
  /* A full pipe means the server has more of them waiting than it can use. */
  if (write(vsync_write, &one, 1) != 1 && errno != EAGAIN)
    LOGE("a refresh went unseen: %s", strerror(errno));
}

static void *listen_for_vsync(void *ready) {
  ALooper_prepare(0);
  choreographer = AChoreographer_getInstance();
  sem_post(ready);
  while (choreographer)
    ALooper_pollOnce(-1, NULL, NULL, NULL);
  return NULL;
}

/* Called from the server's thread: Android passes it on to the other one. */
static void vsync(struct panel *panel) {
  (void)panel;
  AChoreographer_postFrameCallback64(choreographer, refreshed, NULL);
}

static bool vsync_init(struct panel *panel) {
  int ends[2];
  sem_t ready;
  pthread_t thread;
  if (pipe2(ends, O_CLOEXEC | O_NONBLOCK) < 0 || sem_init(&ready, 0, 0) < 0)
    return false;
  panel->vsync_fd = ends[0];
  vsync_write = ends[1];
  if (pthread_create(&thread, NULL, listen_for_vsync, &ready) != 0)
    return false;
  pthread_detach(thread);
  sem_wait(&ready);
  sem_destroy(&ready);
  return choreographer != NULL;
}

JNIEXPORT jboolean JNICALL Java_zygone_Screen_serve(
    JNIEnv *env, jclass java, jobject surface, jint listen_fd, jint control_fd,
    jint width, jint height, jint hz, jint width_mm, jint height_mm,
    jint empty_ms, jint top, jint speaker_fd, jint turn, jint zoom,
    jint settings_fd, jint cutout, jint mic_fd) {
  struct stat gpu;
  struct screen screen = {
      .panel = {.glass = {width, height, width_mm, height_mm},
                .hz = hz,
                .camera = top,
                .gpu = stat("/dev/dri/renderD128", &gpu) == 0 ? gpu.st_rdev : 0,
                .lock = lock,
                .post = post,
                .vsync = vsync},
      .window = ANativeWindow_fromSurface(env, surface),
      .control_fd = control_fd,
      .env = env,
      .java = java,
      .show = (*env)->GetStaticMethodID(env, java, "show", "(I)V"),
      .hide = (*env)->GetStaticMethodID(env, java, "hide", "()V"),
      .power = (*env)->GetStaticMethodID(env, java, "power", "(I)V"),
      .pin = (*env)->GetStaticMethodID(env, java, "pin", "(I)V"),
      .touched = (*env)->GetStaticMethodID(env, java, "touched", "()V"),
      .brightness = (*env)->GetStaticMethodID(env, java, "brightness", "(I)I"),
  };
  panel_camera(&screen.panel, cutout != 0 || top <= 0);
  if (!screen.window || !screen.show || !screen.hide || !screen.power ||
      !screen.pin || !screen.touched || !screen.brightness ||
      ANativeWindow_setBuffersGeometry(screen.window, width, height,
                                       WINDOW_FORMAT_RGBA_8888) != 0)
    return JNI_FALSE;
  if (!vsync_init(&screen.panel)) {
    LOGE("Android does not say when the panel refreshes");
    return JNI_FALSE;
  }
  panel_view(&screen.panel, turn == 90 || turn == 180 || turn == 270 ? turn : 0,
             zoom >= ZOOM_LEAST && zoom <= ZOOM_MOST ? zoom : 100);
  layer_init(&screen.panel, screen.window);
  screen.server = server_create(listen_fd, &screen.panel,
                                &(struct server_events){.picture = picture,
                                                        .gpu_user = gpu_user,
                                                        .active = active,
                                                        .setting = setting,
                                                        .leave = leave,
                                                        .data = &screen,
                                                        .empty_ms = empty_ms});
  if (!screen.server)
    return JNI_FALSE;
  server_watch(screen.server, control_fd, control, &screen);
  server_settings(screen.server, settings_fd);
  if (!speaker_start(speaker_fd))
    LOGE("no sound: no thread for it");
  if (!mic_start(mic_fd))
    LOGE("no microphone: no thread for it");
  server_run(screen.server);
  call(&screen, screen.pin, 0); /* Android's media volume as it was */
  server_destroy(screen.server);
  ANativeWindow_release(screen.window);
  return JNI_TRUE;
}
