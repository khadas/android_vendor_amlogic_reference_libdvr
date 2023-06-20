/*
* Copyright (c) 2025 Amlogic, Inc. All rights reserved.
*
* This source code is subject to the terms and conditions defined in the
* file 'LICENSE' which is part of this source code package.
*
* Description:
*/

#include <unistd.h>
#include <string.h>
#include <fcntl.h>
#include <stdio.h>

//#include "dvr_types.h"

#define DISABLE 1

typedef struct {
  char name[64];
  int fd;
} file_t;

#define FILE_MAX 16
file_t files[FILE_MAX];

static char *location = "/data";

static int count;

static int find_fd(char *name, int term)
{
  int found = 0;

  int i;
  int ifree = -1;
  for (i = 0; i < FILE_MAX; i++) {
    if (strcmp(name, files[i].name) == 0) {
      found = 1;
      break;
    }
    if (ifree == -1 && !strlen(files[i].name)) {
      ifree = i;
    }
  }

  if (found) {
    if (term/*close*/) {
      files[i].name[0] = '\0';
      close(files[i].fd);
      files[i].fd = -1;
      return -1;
    } else {//found
      return files[i].fd;
    }
  } else if (!term){//not found
    if (ifree < 0)//full
      return -1;

    char path[128];
    sprintf(path, "%s/%s", location, name);
    int fd = creat(path, 0666);
    if (fd > 0) {
      stpcpy(files[ifree].name, name);
      files[ifree].fd = fd;
      return fd;
    }
    return -1;
  }
  return -1;
}

int dump(char *name, void *buf, size_t size)
{
  if (DISABLE)
    return 0;

  int fd = find_fd(name, 0);
  if (fd > 0) {
    int len = write(fd, buf, size);
    return len;
  }
  return 0;
}

void dump_close(char *name)
{
  if (DISABLE)
    return;

  find_fd(name, 1);
}

int dump_piece(char *basename, void *buf, size_t size, int *sn)
{
  if (DISABLE)
    return 0;

  char name[64];

  snprintf(name, 63, "%s-%d", basename, count);

  if (sn)
    *sn = count;

  count++;

  int ret = dump(name, buf, size);
  dump_close(name);

  return ret;
}
