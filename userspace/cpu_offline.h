/* Offline every secondary CPU via sysfs.  The spaghettify driver refuses
 * its ioctls when num_online_cpus() != 1, so a tool that doesn't do this
 * will get -EBUSY on first contact.  Call once at startup. */
#ifndef CPU_OFFLINE_H
#define CPU_OFFLINE_H

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void offline_secondary_cpus(void)
{
  DIR *d;
  struct dirent *e;
  char path[512];
  int n_offlined = 0;

  d = opendir("/sys/devices/system/cpu");
  if (!d) {
    perror("opendir /sys/devices/system/cpu");
    exit(1);
  }

  while ((e = readdir(d))) {
    int idx, fd;
    char trailing = 0;
    if (sscanf(e->d_name, "cpu%d%c", &idx, &trailing) != 1) continue;
    if (idx == 0) continue;
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/%s/online", e->d_name);
    fd = open(path, O_WRONLY);
    if (fd < 0) continue;  /* no 'online' file -> not hot-pluggable */
    if (write(fd, "0", 1) < 0) {
      fprintf(stderr, "failed to offline %s: %s\n", e->d_name, strerror(errno));
      close(fd);
      closedir(d);
      exit(1);
    }
    close(fd);
    n_offlined++;
  }
  closedir(d);
  fprintf(stderr, "offlined %d secondary CPU(s)\n", n_offlined);
}

#endif
