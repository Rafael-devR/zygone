/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "zygone.h"

#include "guest_files.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define DROIDSPACES "/data/local/Droidspaces/bin/droidspaces"
#define CONTAINERS "/data/local/Droidspaces/Containers"

pid_t target_init(const struct target *target) {
  char out[64];
  if (!target->container)
    return 0;
  return RUN(out, sizeof(out), DROIDSPACES, "-n", target->container, "pid") ==
                     0 &&
                 atoi(out) > 0
             ? atoi(out)
             : -1;
}

static pid_t container_pid(const char *name) {
  const pid_t pid = target_init(&(struct target){.container = name});
  if (pid < 0)
    fprintf(stderr, "the container '%s' is not running\n", name);
  return pid;
}

static bool same_file(int a, int b) {
  struct stat sa, sb;
  return fstat(a, &sa) == 0 && fstat(b, &sb) == 0 && sa.st_ino == sb.st_ino &&
         sa.st_dev == sb.st_dev;
}

static int open_in(int dir, const char *path, int flags) {
  return openat(dir, path, flags | O_CLOEXEC);
}

/* Becomes root of the container that init pid runs. In an unprivileged
 * container that is an ordinary user of the phone, and the phone's own root
 * does not exist there at all. */
static bool enter_container(pid_t pid) {
  char path[32], label[256];
  snprintf(path, sizeof(path), "/proc/%d", (int)pid);
  const int proc = open(path, O_PATH | O_DIRECTORY | O_CLOEXEC);
  const int user = open_in(proc, "ns/user", O_RDONLY),
            mount = open_in(proc, "ns/mnt", O_RDONLY);
  const int root = open_in(proc, "root", O_PATH | O_DIRECTORY);
  const int own_user = open("/proc/self/ns/user", O_RDONLY | O_CLOEXEC);
  /* A kernel built without user namespaces has no such file for anyone. */
  const bool no_users = own_user < 0 && errno == ENOENT;
  if ((!no_users && (user < 0 || own_user < 0)) || mount < 0 || root < 0) {
    perror("open the container");
    return false;
  }
  /* SELinux decides by label who may connect to a socket, so ours gets the
   * container's own. */
  const int from = open_in(proc, "attr/current", O_RDONLY);
  const int to =
      open("/proc/thread-self/attr/sockcreate", O_WRONLY | O_CLOEXEC);
  const ssize_t size = from >= 0 ? read(from, label, sizeof(label)) : -1;
  if (to < 0 || size <= 0 || write(to, label, (size_t)size) != size)
    perror("warning: could not label the socket like the container");

  if (!no_users && !same_file(user, own_user) &&
      setns(user, CLONE_NEWUSER) < 0) {
    perror("enter the container's users");
    return false;
  }
  if (setns(mount, CLONE_NEWNS) < 0 || fchdir(root) < 0 || chroot(".") < 0 ||
      chdir("/") < 0) {
    perror("enter the container's files");
    return false;
  }
  return true;
}

pid_t target_fork(const struct target *target, int (*work)(void *data),
                  void *data, int keep_fd) {
  const pid_t container =
      target->container ? container_pid(target->container) : 0;
  if (container < 0)
    return -1;
  const pid_t pid = fork();
  if (pid != 0)
    return pid;

  if (container > 0 ? !enter_container(container)
                    : chroot(target->root) < 0 || chdir("/") < 0) {
    if (target->root)
      perror(target->root);
    _exit(1);
  }
  if (setgroups(0, NULL) < 0 || setresgid(0, 0, 0) < 0 ||
      setresuid(0, 0, 0) < 0) {
    perror("become the container's root");
    _exit(1);
  }
  if (keep_fd >= 0)
    keep_fd = dup2(keep_fd, 3);
  close_from(keep_fd >= 0 ? 4 : 3);
  umask(022);
  const int status = work(data);
  fflush(NULL);
  _exit(status);
}

static int wait_for(pid_t pid) {
  int status;
  while (pid > 0 && waitpid(pid, &status, 0) < 0)
    if (errno != EINTR)
      return -1;
  return pid > 0 && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static int make_socket(void *data) {
  (void)data;
  static const char env[] =
      "# Written by zygone. Use it with: . " GUEST_ENV "\n"
      "export WAYLAND_DISPLAY=" GUEST_SOCKET "\n";
  const struct sockaddr_un address = {.sun_family = AF_UNIX,
                                      .sun_path = GUEST_SOCKET};
  mkdir("/run", 0755); /* a bare chroot may not have it */
  if (mkdir(GUEST_DIR, 0755) < 0 && errno != EEXIST) {
    perror(GUEST_DIR);
    return 1;
  }
  unlink(GUEST_SOCKET);
  const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  /* Any user of the guest may use the screen, like the one person in front of
   * it. */
  if (fd < 0 ||
      bind(fd, (const struct sockaddr *)&address, sizeof(address)) < 0 ||
      chmod(GUEST_SOCKET, 0666) < 0 || listen(fd, 16) < 0) {
    perror(GUEST_SOCKET);
    return 1;
  }
  unlink(GUEST_SPEAKER);
  /* Open for writing too, or it would end whenever the guest closes it. */
  const int speaker =
      mkfifo(GUEST_SPEAKER, 0666) == 0 && chmod(GUEST_SPEAKER, 0666) == 0
          ? open(GUEST_SPEAKER, O_RDWR | O_NONBLOCK | O_CLOEXEC)
          : -1;
  /* Now, while it is empty. A pipe cannot be made smaller than what is in it,
   * and a guest may fill it before anybody plays it. */
  if (speaker >= 0)
    fcntl(speaker, F_SETPIPE_SZ, SPEAKER_PIPE_BYTES);
  if (speaker < 0) {
    perror(GUEST_SPEAKER);
    return 1;
  }
  unlink(GUEST_CONTROL);
  /* Anybody may write a setting, as anybody may use the screen. Nobody else
   * reads it: what one wrote is not another's to take. */
  const int control =
      mkfifo(GUEST_CONTROL, 0622) == 0 && chmod(GUEST_CONTROL, 0622) == 0
          ? open(GUEST_CONTROL, O_RDWR | O_NONBLOCK | O_CLOEXEC)
          : -1;
  if (control < 0) {
    perror(GUEST_CONTROL);
    return 1;
  }
  unlink(GUEST_MIC);
  /* Open for writing too, or it would end whenever the guest closes it. Whoever
   * is in the guest may read it. Only the phone writes. */
  const int mic = mkfifo(GUEST_MIC, 0666) == 0 && chmod(GUEST_MIC, 0666) == 0
                      ? open(GUEST_MIC, O_RDWR | O_NONBLOCK | O_CLOEXEC)
                      : -1;
  if (mic >= 0)
    fcntl(mic, F_SETPIPE_SZ, MIC_PIPE_BYTES);
  if (mic < 0) {
    perror(GUEST_MIC);
    return 1;
  }
  if (!write_file(GUEST_ENV, env, sizeof(env) - 1, 0644))
    return 1;
  return send_fd(3, "S", 1, fd) && send_fd(3, "S", 1, speaker) &&
                 send_fd(3, "S", 1, control) && send_fd(3, "S", 1, mic)
             ? 0
             : 1;
}

/* Same file, whatever its name is. */
static bool same_path(const char *a, const char *b) {
  struct stat sa, sb;
  return stat(a, &sa) == 0 && stat(b, &sb) == 0 && sa.st_ino == sb.st_ino &&
         sa.st_dev == sb.st_dev;
}

bool target_has(const struct target *target, pid_t pid) {
  char theirs[40], ours[40];
  if (!target->container) {
    snprintf(theirs, sizeof(theirs), "/proc/%d/root", (int)pid);
    return same_path(theirs, target->root);
  }
  const pid_t init = container_pid(target->container);
  snprintf(theirs, sizeof(theirs), "/proc/%d/ns/pid", (int)pid);
  snprintf(ours, sizeof(ours), "/proc/%d/ns/pid", (int)init);
  return init > 0 && same_path(theirs, ours);
}

bool target_listen(const struct target *target, struct guest_fds *fds) {
  int pair[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) < 0)
    return false;
  const pid_t pid = target_fork(target, make_socket, NULL, pair[1]);
  close(pair[1]);
  fds->listen = pid > 0 ? receive_fd(pair[0]) : -1;
  fds->speaker = pid > 0 ? receive_fd(pair[0]) : -1;
  fds->control = pid > 0 ? receive_fd(pair[0]) : -1;
  fds->mic = pid > 0 ? receive_fd(pair[0]) : -1;
  close(pair[0]);
  wait_for(pid);
  if (fds->listen >= 0 && fds->speaker >= 0 && fds->control >= 0 &&
      fds->mic >= 0)
    return true;
  target_close(fds);
  return false;
}

void target_close(const struct guest_fds *fds) {
  if (fds->listen >= 0)
    close(fds->listen);
  if (fds->speaker >= 0)
    close(fds->speaker);
  if (fds->control >= 0)
    close(fds->control);
  if (fds->mic >= 0)
    close(fds->mic);
}

static int remove_files(void *data) {
  (void)data;
  unlink(GUEST_SOCKET);
  unlink(GUEST_SPEAKER);
  unlink(GUEST_CONTROL);
  unlink(GUEST_MIC);
  unlink(GUEST_ENV);
  rmdir(GUEST_DIR);
  return 0;
}

void target_clean(const struct target *target) {
  wait_for(target_fork(target, remove_files, NULL, -1));
}

bool container_prepare(const char *name) {
  char path[256], line[256];
  const int size =
      snprintf(path, sizeof(path), CONTAINERS "/%s/container.config", name);
  if (size < 0 || size >= (int)sizeof(path) || strchr(name, '/')) {
    fprintf(stderr, "'%s' is not a container's name\n", name);
    return false;
  }
  for (char *c = path + sizeof(CONTAINERS); *c && *c != '/'; c++)
    if (*c == ' ')
      *c = '-'; /* as Droidspaces names its folders */
  FILE *config = fopen(path, "re");
  if (!config) {
    perror(path);
    return false;
  }
  bool host = false;
  while (fgets(line, sizeof(line), config))
    host |= !strcmp(line, "net_mode=host\n");
  fclose(config);
  if (!host)
    fprintf(stderr,
            "warning: '%s' has no host networking. Nothing joins a "
            "network for it while Android is gone.\n",
            name);
  container_stop(name);
  return true;
}

/* With a limit: Android is gone by then, and must not wait for ever. */
bool container_start(const char *name) {
  if (RUN(NULL, 0, "timeout", "40", DROIDSPACES, "-n", name, "start") == 0)
    return true;
  fprintf(stderr, "the container '%s' did not start\n", name);
  return false;
}

void container_stop(const char *name) {
  char out[64];
  if (RUN(out, sizeof(out), DROIDSPACES, "-n", name, "pid") != 0 ||
      atoi(out) <= 0)
    return; /* it ended by itself */
  if (RUN(NULL, 0, "timeout", "40", DROIDSPACES, "-n", name, "stop") != 0)
    fprintf(stderr, "the container '%s' did not stop\n", name);
}
