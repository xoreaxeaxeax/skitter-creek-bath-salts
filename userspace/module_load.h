/* (Re)load the spaghettify kernel module before tool startup.  The driver
 * carries state across ioctls (toggled MSRs, mapped iomem); reloading fresh
 * per invocation matches the working configuration and avoids the tool
 * inheriting a half-configured driver from a previous run.  Caller must
 * already be root (these tools all require sudo).  The .ko is located
 * relative to the tool binary, mirroring the in-tree layout:
 * <binary_dir>/../kernel/spaghettify.ko. */
#ifndef MODULE_LOAD_H
#define MODULE_LOAD_H

#include <libgen.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void reload_spaghettify_module(void)
{
  char exe[PATH_MAX];
  char ko[PATH_MAX];
  char cmd[PATH_MAX + 64];
  ssize_t n;
  char *dir;
  int rc;

  n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
  if (n < 0) {
    perror("readlink /proc/self/exe");
    exit(1);
  }
  exe[n] = '\0';
  dir = dirname(exe);

  if (snprintf(ko, sizeof(ko), "%s/../kernel/spaghettify.ko", dir) >= (int)sizeof(ko)) {
    fprintf(stderr, "spaghettify.ko path too long\n");
    exit(1);
  }

  /* rmmod first; ignore failure (module may not be loaded). */
  (void)system("rmmod spaghettify 2>/dev/null");

  if (snprintf(cmd, sizeof(cmd), "insmod '%s'", ko) >= (int)sizeof(cmd)) {
    fprintf(stderr, "insmod command too long\n");
    exit(1);
  }
  rc = system(cmd);
  if (rc != 0) {
    fprintf(stderr, "insmod %s failed (status %d)\n", ko, rc);
    exit(1);
  }
}

#endif
