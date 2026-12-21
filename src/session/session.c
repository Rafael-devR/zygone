/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
/* Waits for a guest, gives it the panel, and takes the panel back. */
#include "zygone.h"

#include "../clawd/clawd.h"
#include "control.h"
#include "guest_files.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LOCK ZG_DIR "/lock"
#define LOG ZG_DIR "/log"
#define MOUSE ZG_DIR "/mouse"       /* its speed in percent */
#define TOUCHPAD ZG_DIR "/touchpad" /* 1 if the touchscreen moves it */
#define TURN ZG_DIR "/turn"         /* degrees the picture is turned */
#define ZOOM ZG_DIR "/zoom"         /* percent it is shown larger */
#define BUTTON ZG_DIR "/button"     /* where the menu's button was put */
#define CUTOUT ZG_DIR "/cutout"     /* 1: the picture goes under the camera */

/* After Volume Down, a desktop that restarts itself must not take the panel
 * right back. */
#define REST_SECONDS 5

/* How long the panel stays with the guest after its last window. A container
 * that booted for us is stopped after that, so its desktop gets time to
 * restart. */
#define EMPTY_MS 2000
#define EMPTY_BOOTED_MS 10000

/* How long Volume Down is held to leave a takeover. A short press there is for
 * the volume. */
#define HOLD_MS 5000
/* The GPU's floor goes when the screen has said nothing for this long: two of
 * its messages missed. */
#define FLOOR_MS (ACTIVE_MS * 5 / 2)

/* How long a container has from its start to its first window. */
#define BOOT_SECONDS 90

/* How long a guest that restarts may be gone during a takeover: what a
 * container gets to start. */
#define RESTART_SECONDS 40

static sigset_t blocked;

static bool kept(const char *path, int32_t *number) {
  FILE *file = fopen(path, "re");
  const bool found = file && fscanf(file, "%d", number) == 1;
  if (file)
    fclose(file);
  return found;
}

static bool keep_number(const char *path, int number) {
  char text[16];
  const int size = snprintf(text, sizeof(text), "%d\n", number);
  mkdir(ZG_DIR, 0755);
  return write_file(path, text, (size_t)size, 0600);
}

/* What the guest wrote into its control pipe, kept as the command would keep
 * it. The screen process read that from the guest, so the range is checked
 * again here, as root. */
static bool keep_setting(int kind, int value) {
  const char *const path =
      kind == CONTROL_MOUSE && value >= MOUSE_LEAST && value <= MOUSE_MOST
          ? MOUSE
      : kind == CONTROL_TOUCHPAD && (value == 0 || value == 1) ? TOUCHPAD
      : kind == CONTROL_TURN && value >= 0 && value < 360 && value % 90 == 0
          ? TURN
      : kind == CONTROL_ZOOM && value >= ZOOM_LEAST && value <= ZOOM_MOST ? ZOOM
      : kind == CONTROL_BUTTON && value >= 0 && value < 2000 ? BUTTON
      : kind == CONTROL_CUTOUT && (value == 0 || value == 1) ? CUTOUT
                                                             : NULL;
  return path && keep_number(path, value);
}

static pid_t start_screen(const struct screen_info *screen,
                          const struct guest_fds *guest, int control_fd,
                          int empty_ms) {
  const pid_t pid = fork();
  if (pid != 0)
    return pid;
  char numbers[15][12];
  int32_t turn = 0, zoom = 100, cutout = 0;
  kept(TURN, &turn);
  kept(ZOOM, &zoom);
  kept(CUTOUT, &cutout);
  /* Out of the way first: one of these may be 3 to 6 itself. */
  const int listen_copy = fcntl(guest->listen, F_DUPFD, 10),
            control_copy = fcntl(control_fd, F_DUPFD, 10),
            speaker_copy = fcntl(guest->speaker, F_DUPFD, 10),
            settings_copy = fcntl(guest->control, F_DUPFD, 10),
            mic_copy = fcntl(guest->mic, F_DUPFD, 10);
  dup2(listen_copy, 3);
  dup2(control_copy, 4);
  dup2(speaker_copy, 5);
  dup2(settings_copy, 6);
  dup2(mic_copy, 7);
  const int values[] = {3,
                        4,
                        screen->width,
                        screen->height,
                        screen->hz,
                        screen->width_mm,
                        screen->height_mm,
                        empty_ms,
                        screen->top,
                        5,
                        turn,
                        zoom,
                        6,
                        cutout,
                        7};
  for (int i = 0; i < 15; i++)
    snprintf(numbers[i], sizeof(numbers[i]), "%d", values[i]);
  /* It reads messages from a guest we may not trust, so it is not root. */
  exec_java(8, (const char *const[]){
                   "zygone.Screen", PAYLOAD_LIB, numbers[0], numbers[1],
                   numbers[2], numbers[3], numbers[4], numbers[5], numbers[6],
                   numbers[7], numbers[8], numbers[9], numbers[10], numbers[11],
                   numbers[12], numbers[13], numbers[14], NULL});
  return -1;
}

/* What has to be known before Android's UI is gone. */
struct booted {
  struct screen_info screen;
  int backlight;
};

enum end { END_GUEST, END_RESTART, END_VOLUME_DOWN, END_STOPPED, END_FAILED };

static long long now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

static void volume(int screen_fd, int louder) {
  const struct control_message message = {.type = CONTROL_VOLUME,
                                          .louder = louder};
  send_fd(screen_fd, &message, sizeof(message), -1);
}

static void power(int screen_fd, bool on, int backlight) {
  const struct control_message message = {
      .type = on ? CONTROL_WAKE : CONTROL_SLEEP, .backlight = backlight};
  send_fd(screen_fd, &message, sizeof(message), -1);
}

/* What `zygone mouse`, `touchpad`, `rotate` and `scale` kept. */
static void send_mouse(int screen_fd) {
  struct control_message speed = {.type = CONTROL_MOUSE},
                         pad = {.type = CONTROL_TOUCHPAD},
                         turn = {.type = CONTROL_TURN},
                         zoom = {.type = CONTROL_ZOOM},
                         button = {.type = CONTROL_BUTTON},
                         cutout = {.type = CONTROL_CUTOUT};
  if (kept(MOUSE, &speed.speed))
    send_fd(screen_fd, &speed, sizeof(speed), -1);
  if (kept(TOUCHPAD, &pad.touchpad))
    send_fd(screen_fd, &pad, sizeof(pad), -1);
  if (kept(TURN, &turn.turn))
    send_fd(screen_fd, &turn, sizeof(turn), -1);
  if (kept(ZOOM, &zoom.zoom))
    send_fd(screen_fd, &zoom, sizeof(zoom), -1);
  if (kept(BUTTON, &button.button))
    send_fd(screen_fd, &button, sizeof(button), -1);
  if (kept(CUTOUT, &cutout.cutout))
    send_fd(screen_fd, &cutout, sizeof(cutout), -1);
}

static void send_devices(int screen_fd, struct input *input) {
  int fd;
  bool keyboard, mouse;
  while (input_new_device(input, &fd, &keyboard, &mouse)) {
    const struct control_message message = {
        .type = CONTROL_DEVICE, .keyboard = keyboard, .mouse = mouse};
    send_fd(screen_fd, &message, sizeof(message), fd);
    printf("%s%s%s\n", keyboard ? "keyboard" : "",
           keyboard && mouse ? " and " : "", mouse ? "mouse" : "");
  }
}

/* The screen process names the pid, and it reads what a guest sends. So only
 * for a process of the guest: with this file its GPU memory can be read. */
/* Without a takeover: Android's UI shows again and has the touchscreen and the
 * keys, while the guest stays connected, and still, as nothing is shown. */
static void pin(int screen_fd, bool on) {
  const struct control_message message = {.type = CONTROL_PIN, .pin = on};
  send_fd(screen_fd, &message, sizeof(message), -1);
}

/* The volume keys are the guest's while it is shown, and Android's media volume
 * on the speaker waits at its top, so the guest's volume is the one. In a
 * takeover nobody else reads the keys; without one they are taken from
 * Android, and a phone that cannot pass its power key on keeps today's two
 * volumes. */
static bool guest_keys(int screen_fd, struct input *input, bool takeover) {
  const bool keys = takeover || input_take_keys(input);
  if (keys)
    pin(screen_fd, true);
  else
    printf("the volume keys stay Android's: no /dev/uinput to pass Power on\n");
  return keys;
}

static void hide(int screen_fd, struct input *input, long long *floor_until) {
  const struct control_message message = {.type = CONTROL_HIDE};
  send_fd(screen_fd, &message, sizeof(message), -1);
  pin(screen_fd, false);
  input_close(input);
  floor_release("");
  *floor_until = 0;
  printf("Android shows; `zygone show` brings the guest back\n");
}

/* As when the guest was shown first, with Android's UI still up. */
static bool show_again(int screen_fd, struct input *input) {
  struct control_message message = {.type = CONTROL_SHOW, .backlight = -1};
  if (input_open(input, true)) {
    message.touch_max_x = input->max_x;
    message.touch_max_y = input->max_y;
    message.touch_pressure = input->pressure;
  }
  send_fd(screen_fd, &message, sizeof(message), input->touch);
  send_mouse(screen_fd);
  if (input->watch >= 0)
    send_devices(screen_fd, input);
  return guest_keys(screen_fd, input, false);
}

static void send_gpu(const struct session *session, int screen_fd, int pid) {
  const struct control_message message = {.type = CONTROL_GPU, .pid = pid};
  if (pid <= 0 || !target_has(&session->target, pid))
    return;
  const int fd = borrow_device(pid, "/dev/kgsl-3d0");
  if (fd < 0)
    return; /* another GPU, and nothing to do */
  send_fd(screen_fd, &message, sizeof(message), fd);
  close(fd);
}

/* One visit of a guest, from its first connection until the panel is Android's
 * again. booted is NULL, or the panel already is the guest's. init is the
 * container's, and the visit ends with it. */
static enum end visit(const struct session *session,
                      const struct guest_fds *guest, int signal_fd,
                      const struct booted *booted, pid_t init) {
  struct screen_info screen;
  int pair[2];
  if (booted)
    screen = booted->screen;
  else if (!screen_read(&screen))
    return END_FAILED;
  if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) < 0)
    return END_FAILED;
  const pid_t pid = start_screen(&screen, guest, pair[1],
                                 booted ? EMPTY_BOOTED_MS : EMPTY_MS);
  close(pair[1]);
  if (pid < 0) {
    close(pair[0]);
    return END_FAILED;
  }
  struct input input = {.touch = -1, .watch = -1};
  bool asleep = false;
  long long held_since = 0;  /* Volume Down, 0 when it is up */
  long long floor_until = 0; /* the GPU's floor, 0 when it is not held */
  int backlight = -1;
  bool ours = booted != NULL;
  bool hidden = false; /* Android's UI shows, the guest stays: no takeover */
  bool keys = false;   /* the volume keys are the guest's */
  enum end end = END_GUEST;

  for (bool done = false; !done;) {
    struct pollfd fds[3 + MAX_KEYS] = {{.fd = pair[0], .events = POLLIN},
                                       {.fd = signal_fd, .events = POLLIN},
                                       {.fd = input.watch, .events = POLLIN}};
    for (int i = 0; i < input.key_count; i++)
      fds[3 + i] = (struct pollfd){.fd = input.keys[i], .events = POLLIN};
    const long long now = now_ms();
    long long wait = 2000;
    if (held_since && held_since + HOLD_MS - now < wait)
      wait = held_since + HOLD_MS - now;
    if (floor_until && floor_until - now < wait)
      wait = floor_until - now;
    if (poll(fds, (nfds_t)(3 + input.key_count), wait > 0 ? (int)wait : 0) <
            0 &&
        errno != EINTR)
      break;
    if (floor_until && now_ms() >= floor_until) {
      floor_release("");
      floor_until = 0;
    }
    if (ours)
      takeover_tick();
    if (init > 0 && kill(init, 0) < 0) {
      printf("the guest restarts\n");
      end = END_RESTART;
      done = true;
    }
    for (int i = 0; i < input.key_count; i++) {
      if (!fds[3 + i].revents)
        continue;
      const struct pressed pressed = input_pressed(&input, i);
      if (pressed.volume_down)
        held_since = now_ms();
      if (pressed.volume_down_released) {
        if (held_since && keys && now_ms() - held_since < HOLD_MS)
          volume(pair[0], -1);
        held_since = 0; /* without a takeover Android changed the volume */
      }
      /* With its UI up, Android does these itself. */
      if (pressed.volume_up && keys)
        volume(pair[0], 1);
      if (pressed.power && ours) {
        asleep = !asleep;
        power(pair[0], !asleep, backlight);
      }
    }
    /* Held, for when nothing else answers. Without a takeover Android's UI
     * only shows again, over a guest that stays. */
    if (held_since && now_ms() - held_since >= HOLD_MS) {
      printf("Volume Down\n");
      held_since = 0;
      if (ours) {
        end = END_VOLUME_DOWN;
        done = true;
      } else {
        hide(pair[0], &input, &floor_until);
        hidden = true;
        keys = false;
      }
    }
    if (fds[2].revents) {
      usleep(200000); /* a new node gets its name first, and then its owner */
      send_devices(pair[0], &input);
    }
    struct signalfd_siginfo info;
    const bool signalled =
        fds[1].revents &&
        read(signal_fd, &info, sizeof(info)) == (ssize_t)sizeof(info);
    if (signalled && info.ssi_signo == SIGUSR1) {
      send_mouse(pair[0]);
    } else if (signalled && info.ssi_signo == SIGUSR2) {
      if (hidden) { /* `zygone show` */
        printf("showing the guest again\n");
        keys = show_again(pair[0], &input);
        hidden = false;
      }
    } else if (fds[1].revents) {
      end = END_STOPPED;
      done = true;
    }
    struct screen_message message;
    if (!fds[0].revents || done)
      continue;
    if (recv(pair[0], &message, sizeof(message), 0) !=
        (ssize_t)sizeof(message)) {
      done = true; /* the last window is gone, or the screen process is */
      continue;
    }
    if (message.type == SCREEN_GPU) {
      send_gpu(session, pair[0], message.pid);
      continue;
    }
    if (message.type == SCREEN_SETTING) {
      if (keep_setting(message.setting, message.value))
        send_mouse(pair[0]);
      continue;
    }
    if (message.type == SCREEN_LEAVE) {
      printf("Back to Android, from the menu\n");
      if (ours) {
        end = END_VOLUME_DOWN; /* the same way back */
        done = true;
      } else if (!hidden) {
        hide(pair[0], &input, &floor_until);
        hidden = true;
        keys = false;
      }
      continue;
    }
    if (message.type == SCREEN_ACTIVE) {
      if (!hidden) {
        floor_hold("");
        floor_until = now_ms() + FLOOR_MS;
      }
      continue;
    }
    if (hidden)
      continue; /* only `zygone show` shows it again */
    struct control_message show = {
        .type = CONTROL_SHOW, .backlight = booted ? booted->backlight : -1};
    if (session->takeover && !ours && takeover_allowed()) {
      ours = true;
      show.backlight = take_over(NULL);
    }
    input_close(&input); /* a grab must never outlive its descriptor */
    if (input_open(&input, true)) {
      show.touch_max_x = input.max_x;
      show.touch_max_y = input.max_y;
      show.touch_pressure = input.pressure;
    } else {
      fprintf(stderr, "no touch: there is no touchscreen, or no Volume Down "
                      "key to get it back with\n");
    }
    printf("showing the guest, %dx%d at %d Hz\n", screen.width, screen.height,
           screen.hz);
    backlight = show.backlight;
    if (!send_fd(pair[0], &show, sizeof(show), input.touch))
      done = true;
    send_mouse(pair[0]);
    if (input.watch >= 0)
      send_devices(pair[0], &input);
    keys = guest_keys(pair[0], &input, ours);
  }
  floor_release("");
  if (asleep) {
    power(pair[0], true, backlight); /* or the way back would not be seen */
    usleep(500000);
  }
  input_close(&input);
  end_child(pid);
  close(pair[0]);
  if (ours && !booted)
    give_back();
  return end;
}

static void drain(int listen_fd) {
  for (int i = 0; i < REST_SECONDS * 10; i++) {
    struct pollfd fd = {.fd = listen_fd, .events = POLLIN};
    if (poll(&fd, 1, 100) > 0) {
      const int client = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
      if (client >= 0)
        close(client);
    }
  }
}

static int run_clawd(void *data) {
  const struct session *session = data;
  return session->clawd_seconds
             ? clawd_run(GUEST_SOCKET, session->clawd_seconds, NULL)
             : clawd_run(GUEST_SOCKET, BOOT_SECONDS, session->target.container);
}

/* Waits until a guest that went away runs again, and makes the socket in the
 * new one: its /run is another. False if zygone is told to stop, and in a
 * takeover also after RESTART_SECONDS or when Volume Down is held. */
static bool rejoin(const struct session *session, struct guest_fds *guest,
                   int signal_fd, bool booted, pid_t *init) {
  target_close(guest);
  *guest = (struct guest_fds){-1, -1, -1, -1};
  struct input input = {.touch = -1, .watch = -1};
  if (booted)
    input_open(&input, false); /* for its keys: nobody else reads them now */
  const long long until = now_ms() + RESTART_SECONDS * 1000LL;
  long long held_since = 0;
  bool back = false, leave = false;
  while (!back && !leave && (!booted || now_ms() < until)) {
    struct pollfd fds[1 + MAX_KEYS] = {{.fd = signal_fd, .events = POLLIN}};
    for (int i = 0; i < input.key_count; i++)
      fds[1 + i] = (struct pollfd){.fd = input.keys[i], .events = POLLIN};
    poll(fds, (nfds_t)(1 + input.key_count), booted ? 1000 : 3000);
    if (booted)
      takeover_tick();
    struct signalfd_siginfo info;
    if (fds[0].revents &&
        (read(signal_fd, &info, sizeof(info)) != (ssize_t)sizeof(info) ||
         (info.ssi_signo != SIGUSR1 && info.ssi_signo != SIGUSR2)))
      leave = true;
    for (int i = 0; i < input.key_count; i++) {
      if (!fds[1 + i].revents)
        continue;
      const struct pressed pressed = input_pressed(&input, i);
      if (pressed.volume_down)
        held_since = now_ms();
      if (pressed.volume_down_released)
        held_since = 0;
    }
    if (held_since && now_ms() - held_since >= HOLD_MS) {
      printf("Volume Down\n");
      leave = true;
    }
    const pid_t now = target_init(&session->target);
    if (!leave && now > 0 && target_listen(&session->target, guest)) {
      *init = now;
      back = true;
    }
  }
  input_close(&input);
  if (back)
    printf("the guest is back\n");
  return back;
}

static int serve(const struct session *session, struct guest_fds *guest,
                 const struct booted *booted) {
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGTERM);
  sigaddset(&signals, SIGINT);
  /* Not SIGHUP: leave_app_groups() keeps it blocked and unread, so a terminal
   * that hangs up, its app gone in a takeover, ends no visit. Ctrl+C, `zygone
   * stop` and Volume Down still do. */
  sigaddset(&signals, SIGUSR1);
  sigaddset(&signals, SIGUSR2); /* `zygone show` */
  sigprocmask(SIG_BLOCK, &signals, &blocked);
  const int signal_fd = signalfd(-1, &signals, SFD_CLOEXEC);
  int status = 0;
  pid_t clawd = -1;
  const bool once = session->clawd_seconds || booted;
  if (once)
    clawd = target_fork(&session->target, run_clawd, (void *)session, -1);
  pid_t init = target_init(&session->target);

  for (bool stop = false; !stop;) {
    struct pollfd fds[] = {{.fd = guest->listen, .events = POLLIN},
                           {.fd = signal_fd, .events = POLLIN}};
    /* A guest that was booted shows the splash at once. If not even it
     * connects, nothing will, and nobody could press Volume Down either. */
    /* Now and then, to see a container restart while nobody is shown. */
    const int ready = poll(fds, 2,
                           booted     ? EMPTY_BOOTED_MS
                           : init > 0 ? 2000
                                      : -1);
    bool restart = !booted && ready == 0 && kill(init, 0) < 0;
    if (ready == 0 && booted) {
      fprintf(stderr, "nothing in the guest connected\n");
      status = 1;
      break;
    }
    if (ready < 0 && errno != EINTR)
      break;
    struct signalfd_siginfo info;
    if (fds[1].revents &&
        (read(signal_fd, &info, sizeof(info)) != (ssize_t)sizeof(info) ||
         (info.ssi_signo != SIGUSR1 && info.ssi_signo != SIGUSR2)))
      break;
    enum end end = END_GUEST;
    if (!restart) {
      if (ready <= 0 || !fds[0].revents)
        continue;
      end = visit(session, guest, signal_fd, booted, init);
      fflush(NULL);
      restart = end == END_RESTART;
    }
    if (restart) {
      /* Its desktop comes again by itself. Clawd says so meanwhile. */
      if (clawd > 0) {
        kill(clawd, SIGKILL);
        waitpid(clawd, NULL, 0);
        clawd = -1;
      }
      if (!rejoin(session, guest, signal_fd, booted != NULL, &init))
        stop = true;
      else if (once)
        clawd = target_fork(&session->target, run_clawd, (void *)session, -1);
      fflush(NULL);
      continue;
    }
    if (end == END_STOPPED || once)
      stop = true;
    else if (end != END_GUEST)
      drain(guest->listen);
    if (end == END_FAILED)
      status = 1;
  }
  if (clawd > 0) {
    int clawd_status;
    for (int i = 0; i < 20 && waitpid(clawd, &clawd_status, WNOHANG) == 0; i++)
      usleep(100000);
    kill(clawd, SIGKILL);
  }
  close(signal_fd);
  return status;
}

/* Held for as long as zygone runs. Its content is the pid. */
static int take_lock(void) {
  if (mkdir(ZG_DIR, 0755) < 0 && errno != EEXIST) {
    perror(ZG_DIR);
    return -1;
  }
  chmod(ZG_DIR, 0755);
  const int fd = open(LOCK, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (fd < 0)
    perror(LOCK);
  else if (flock(fd, LOCK_EX | LOCK_NB) == 0)
    return fd;
  else
    fprintf(stderr, "zygone is already running, see 'zygone status'\n");
  if (fd >= 0)
    close(fd);
  return -1;
}

/* A takeover for a container: Android goes, the container boots into an empty
 * network, and it stops before Android comes back. */
static int boot_and_serve(const struct session *session,
                          const struct screen_info *screen) {
  const char *const name = session->target.container;
  const struct booted booted = {.screen = *screen,
                                .backlight = take_over(name)};
  int status = 1;
  struct guest_fds guest;
  const bool ready =
      container_start(name) && target_listen(&session->target, &guest);
  /* shortcut: the socket comes a moment after the container's init. A desktop
   * that starts sooner than that needs the socket mounted in by Droidspaces. */
  if (ready) {
    status = serve(session, &guest, &booted);
    target_close(&guest);
  }
  give_back();
  return status;
}

static pid_t running_pid(void) {
  char text[16] = "";
  const int fd = open(LOCK, O_RDWR | O_CLOEXEC);
  if (fd < 0)
    return 0;
  const bool held = flock(fd, LOCK_EX | LOCK_NB) < 0;
  const ssize_t n = read(fd, text, sizeof(text) - 1);
  close(fd);
  return held && n > 0 ? atoi(text) : 0;
}

int session_start(const struct session *session) {
  leave_app_groups();
  const int lock = take_lock();
  if (lock < 0)
    return 1;
  struct screen_info screen;
  if (!payload_unpack() || !screen_read(&screen))
    return 1;
  const bool boot =
      session->takeover && session->target.container && !session->clawd_seconds;
  struct guest_fds guest;
  if (boot) {
    if (!takeover_allowed() || !container_prepare(session->target.container))
      return 1;
  } else if (!target_listen(&session->target, &guest)) {
    return 1;
  }

  if (!session->foreground) {
    if (boot)
      printf("Android's UI stops now, and then '%s' starts.\n",
             session->target.container);
    else
      printf("waiting for a guest. In it, run:  . " GUEST_ENV
             "\nthen start a Wayland desktop, or Xwayland.\n");
    fflush(stdout);
    if (daemon(0, 1) < 0) {
      perror("daemon");
      return 1;
    }
    const int log = open(LOG, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    const int null = open("/dev/null", O_RDWR | O_CLOEXEC);
    dup2(null, STDIN_FILENO);
    dup2(log, STDOUT_FILENO);
    dup2(log, STDERR_FILENO);
  }
  /* From here on others know our pid, and this would end us before serve()
   * listens to it. */
  sigset_t speed;
  sigemptyset(&speed);
  sigaddset(&speed, SIGUSR1);
  sigaddset(&speed, SIGUSR2);
  sigprocmask(SIG_BLOCK, &speed, NULL);
  char pid[16];
  const int size = snprintf(pid, sizeof(pid), "%d\n", (int)getpid());
  if (ftruncate(lock, 0) < 0 || pwrite(lock, pid, (size_t)size, 0) != size)
    perror(LOCK);

  int status;
  if (boot) {
    status = boot_and_serve(session, &screen);
  } else {
    status = serve(session, &guest, NULL);
    target_close(&guest);
    target_clean(&session->target);
  }
  unlink(PAYLOAD_JAR);
  unlink(PAYLOAD_LIB);
  return status;
}

int session_stop(void) {
  const pid_t pid = running_pid();
  if (!pid) {
    printf("not running\n");
    return 0;
  }
  if (kill(pid, SIGTERM) < 0) {
    perror("stop");
    return 1;
  }
  /* A container that has to stop first takes up to 40. */
  for (int i = 0; i < 600; i++) {
    if (!running_pid()) {
      printf("stopped\n");
      return 0;
    }
    usleep(100000);
  }
  fprintf(stderr, "pid %d did not stop within 60 seconds\n", (int)pid);
  return 1;
}

/* Keeps a number, and tells the running one to read it. -1: failed. */
static pid_t keep(const char *path, int number) {
  if (!keep_number(path, number))
    return -1;
  const pid_t pid = running_pid();
  if (pid && kill(pid, SIGUSR1) < 0) {
    perror("tell zygone");
    return -1;
  }
  return pid;
}

int session_show(void) {
  const pid_t pid = running_pid();
  if (pid <= 0) {
    fprintf(stderr, "zygone is not running\n");
    return 1;
  }
  if (kill(pid, SIGUSR2) < 0) {
    perror("tell zygone");
    return 1;
  }
  return 0;
}

int session_mouse(int percent) {
  const pid_t pid = keep(MOUSE, percent);
  if (pid >= 0)
    printf("mouse: %d%%%s\n", percent, pid ? "" : ", from the next start on");
  return pid < 0;
}

int session_rotate(int degrees) {
  const pid_t pid = keep(TURN, degrees);
  if (pid >= 0)
    printf("rotate: %d%s\n", degrees, pid ? "" : ", from the next start on");
  return pid < 0;
}

int session_scale(int percent) {
  const pid_t pid = keep(ZOOM, percent);
  if (pid >= 0)
    printf("scale: %d%%%s\n", percent, pid ? "" : ", from the next start on");
  return pid < 0;
}

int session_touchpad(bool on) {
  const pid_t pid = keep(TOUCHPAD, on);
  if (pid >= 0)
    printf("touchpad: %s%s\n", on ? "on" : "off",
           pid ? "" : ", from the next start on");
  return pid < 0;
}

int session_status(void) {
  const pid_t pid = running_pid();
  if (pid)
    printf("running, pid %d, log in " LOG "\n", (int)pid);
  else
    printf("not running\n");
  return pid ? 0 : 1;
}
