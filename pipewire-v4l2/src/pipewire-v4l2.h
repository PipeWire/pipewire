/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2021 Wim Taymans */
/* SPDX-License-Identifier: MIT */

#include "config.h"

#include <fcntl.h>

#ifndef HAVE_OFF64_T
typedef off_t off64_t;	/* off_t is already 64 bits */
#endif

int pw_v4l2_openat(int dirfd, const char *path, int oflag, mode_t mode);
int pw_v4l2_dup(int oldfd);
int pw_v4l2_close(int fd);
int pw_v4l2_ioctl(int fd, unsigned long request, void *arg);
int pw_v4l2_ioctl_time64(int fd, unsigned long request, void *arg);
void *pw_v4l2_mmap(void *addr, size_t length, int prot, int flags, int fd, off64_t offset);
int pw_v4l2_munmap(void *addr, size_t length);
