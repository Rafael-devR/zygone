/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef ZG_ZYGONE_H
#define ZG_ZYGONE_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#define ZG_VERSION "1.2.2"
#define ZG_DIR "/data/local/zygone"

/* The terminal's colours, as Droidspaces has them */
#define C_RESET "\033[0m"
#define C_RED "\033[1;31m"
#define C_GREEN "\033[1;32m"
#define C_YELLOW "\033[1;33m"
#define C_BLUE "\033[1;34m"
#define C_CYAN "\033[1;36m"
#define C_DIM "\033[2m"
#define C_BOLD "\033[1m"

/* core/proc.c */
/* Runs a program and returns its exit status, -1 if it did not run. With out,
 * its standard output goes there as a string, cut to size, without the last
 * newline. */
int run(char *out, size_t size, const char *const argv[]);
#define RUN(out, size, ...)                                                    \
  run(out, size, (const char *const[]){__VA_ARGS__, NULL})
bool send_fd(int socket, const void *data, size_t size,
             int fd); /* fd may be -1 */
int receive_fd(int socket);
/* The same open file that process pid has of a device, or -1. */
int borrow_device(pid_t pid, const char *device);
bool write_file(const char *path, const void *data, size_t size, mode_t mode);
void close_from(int first);
/* Out of the groups Android kills an app by, so zygone does not go with the app
 * or terminal it was started from. Before anything is forked. */
void leave_app_groups(void);

void end_child(pid_t pid); /* asks, and after 2 seconds no longer does */
/* In a child: becomes the system user, with only the first fds open, and runs a
 * class of our jar. SurfaceFlinger and servicemanager accept that user without
 * asking system_server, which may be gone. Does not return. */
void exec_java(int fds, const char *const argv[]);

/* core/payload.c */
bool payload_unpack(void);
extern const char *const PAYLOAD_JAR, *const PAYLOAD_LIB;

/* target/target.c */
/* Where the socket goes: a running Droidspaces container, or a folder that is
 * some system's root. */
struct target {
  const char *container, *root;
};
/* Forks a child that is root inside the target, with only standard input and
 * output left open, and runs work(data) there. Returns its pid, or -1. */
pid_t target_fork(const struct target *target, int (*work)(void *data),
                  void *data, int keep_fd);
/* Our ends of what the guest finds in its root. */
struct guest_fds {
  int listen, speaker, control, mic;
};
/* Makes the socket, the pipes for sound and settings, and the env file inside
 * the target. */
bool target_listen(const struct target *target, struct guest_fds *fds);
void target_close(const struct guest_fds *fds);
void target_clean(const struct target *target);
/* Is that process one of the guest's? */
bool target_has(const struct target *target, pid_t pid);
/* For a takeover, where the container has to boot after Android is gone. */
bool container_prepare(const char *name); /* it exists, and is stopped now */
/* The container's init as the phone sees it, -1 if it does not run, and 0 for
 * a root folder, which has none. Another one after the guest restarted. */
pid_t target_init(const struct target *target);
bool container_start(const char *name);
void container_stop(const char *name);

/* android/screen.c */
struct screen_info {
  int width, height, hz, width_mm, height_mm;
  int top; /* lines that the camera sits in */
};
bool screen_read(struct screen_info *screen);

/* android/takeover.c */
bool takeover_allowed(void); /* false, and says why, when it is not safe */
/* Stops Android's UI, empties the phone's network of Android's rules, and
 * returns the backlight level it had. The way back, ours or the watcher's,
 * first stops container, if not NULL. */
int take_over(const char *container);
void give_back(void);
void takeover_tick(void); /* call every couple of seconds in between */

/* android/floor.c: holds the GPU at its top clock while the guest is in use,
 * as Android's own touch boosts do. root is "" on a phone. */
const char *floor_found(const char *root); /* its node, NULL if none */
void floor_hold(const char *root);         /* again every time; cheap */
void floor_release(const char *root);      /* what was there before */

/* input/input.c */
#define MAX_KEYS 8
#define MAX_DEVICES 16
struct input {
  int touch, max_x, max_y;       /* touch is grabbed, -1 for none */
  bool pressure;                 /* the touchscreen has ABS_MT_PRESSURE */
  int keys[MAX_KEYS], key_count; /* the phone's own buttons */
  /* While the guest has the volume keys: for each grabbed button device with
   * other keys on it, a uinput copy that passes those to Android. -1 for
   * none. */
  int clones[MAX_KEYS];
  bool keys_taken;
  struct {
    char path[32];
    int fd;
  } devices[MAX_DEVICES];  /* keyboards and mice, grabbed */
  int device_count, watch; /* watch is readable when one comes or goes */
};
bool input_open(struct input *input, bool grab);
void input_close(struct input *input);
/* The volume keys are the guest's: each button device with one is grabbed, and
 * what else it carries, Power on most phones, goes on to Android through a
 * uinput copy. False, and nothing taken, where a copy cannot be made. */
bool input_take_keys(struct input *input);
void input_give_keys(struct input *input);
/* Finds one keyboard or mouse that is new, and forgets those that are gone.
 * False when there is none. Call it again until then. */
bool input_new_device(struct input *input, int *fd, bool *keyboard,
                      bool *mouse);
struct pressed {
  bool volume_up, volume_down, volume_down_released, power;
};
/* Reads keys[index]. What is not a volume key goes on to its copy, if any. */
struct pressed input_pressed(struct input *input,
                             int index); /* reads what is there */

/* session/session.c */
struct session {
  struct target target;
  bool takeover, foreground;
  int clawd_seconds; /* not 0: run Clawd in the target, and end with him */
};
int session_start(const struct session *session);
int session_stop(void);
int session_status(void);
int session_show(void);          /* the guest again, after Back to Android */
int session_mouse(int percent);  /* keeps it, and tells the running one */
int session_touchpad(bool on);   /* the same */
int session_rotate(int degrees); /* the same: 0, 90, 180 or 270 */
int session_scale(int percent);  /* the same */

/* cli/check.c */
int check(void);
/* Before an action that draws: each thing Zygone cannot work without, tested
 * again. False, with one line for each that is missing, if any is. */
bool check_ready(void);

/* cli/options.c */
struct option; /* getopt.h's */
/* "[-] what went wrong", on standard error. */
void cli_error(const char *format, ...) __attribute__((format(printf, 1, 2)));
/* getopt_long returned '?' with opterr off: says which mistake it was. */
void cli_bad_option(char **argv, const struct option *options,
                    const char *optstring);
/* True for a command main knows; otherwise says the closest one. */
bool cli_known_command(const char *command, const char *const *commands);

#endif
