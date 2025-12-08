/*
* Copyright (c) 2025 Amlogic, Inc. All rights reserved.
*
* This source code is subject to the terms and conditions defined in the
* file 'LICENSE' which is part of this source code package.
*
* Description:
*/

#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <dlfcn.h>
#include <pthread.h>

#include "dvr_types.h"
#include "ts_indexer.h"
#include "dvr_indexer.h"

#define log_inf(_fmt, ...) DVR_INFO(_fmt, ##__VA_ARGS__)
#define log_err(_fmt, ...) DVR_ERROR(_fmt, ##__VA_ARGS__)

static void *dl;/*handle, for cas only*/
static size_t dl_ref;/*reference count*/

static int (*sects_init)(void);
static int (*sects_deinit)(void);
static int (*sects_open)(size_t*);
static int (*sects_close)(size_t);
static int (*sects_set_video)(size_t, TS_Indexer_VideoParam_t*);
static int (*sects_parse)(size_t, void*, void*, size_t);
static void* (*sects_malloc)(size_t, size_t);
static int (*sects_free)(size_t, void*);
static size_t (*sects_map2inj)(size_t, size_t, size_t);
static size_t (*sects_set_scb)(size_t, size_t);

static int g_no_init;

static pthread_mutex_t dl_lock = PTHREAD_MUTEX_INITIALIZER;
#define dl_lock() pthread_mutex_lock(&dl_lock)
#define dl_unlock() pthread_mutex_unlock(&dl_lock)

static int dvr_ts_indexer_open(dvr_indexer_t *indexer, size_t session)
{
  int ret = -1;
  if (indexer->sec_mode) {
    if (session) {
        indexer->ts_indexer = session;
        ret = 0;
    } else if (sects_open)
      ret = sects_open(&indexer->ts_indexer);
    if (ret != 0)
      indexer->ts_indexer = -1;
  } else {
    indexer->ts_indexer = (size_t)calloc(1, sizeof(TS_Indexer_t));
    if (indexer->ts_indexer)
      ret = ts_indexer_init((TS_Indexer_t *)indexer->ts_indexer);
  }
  return ret;
}

static int dvr_ts_indexer_close(dvr_indexer_t *indexer)
{
  int ret = -1;
  if (indexer->sec_mode) {
    if (!g_no_init && sects_close && indexer->ts_indexer != -1)
      ret = sects_close(indexer->ts_indexer);
    indexer->ts_indexer = -1;
  } else {
    if (indexer->ts_indexer && indexer->ts_indexer != -1) {
      ts_indexer_destroy((TS_Indexer_t *)indexer->ts_indexer);
      free((void *)indexer->ts_indexer);
    }
    indexer->ts_indexer = 0;
    ret = 0;
  }
  return ret;
}

static int dvr_ts_indexer_set_video_params(dvr_indexer_t *indexer, TS_Indexer_VideoParam_t *param)
{
  int ret = -1;
  if (indexer->sec_mode) {
    if (sects_set_video && indexer->ts_indexer != -1)
      ret = sects_set_video(indexer->ts_indexer, param);
  } else {
    if (indexer->ts_indexer && indexer->ts_indexer != -1)
      ret = ts_indexer_set_video_param((TS_Indexer_t *)indexer->ts_indexer, param);
  }
  if (ret == 0) {
      indexer->vparam = *param;
  }
  return ret;
}

static int dvr_ts_indexer_parse(dvr_indexer_t *indexer,
    dvr_indexer_ring_buffer_t *rb,
    dvr_indexer_pusi_t *pa,
    size_t pa_size)
{
  int ret = -1;
  if (indexer->sec_mode) {
    if (sects_parse && indexer->ts_indexer != -1) {
      //log_inf("xxx parse wp:%zx, rp:%zx, sz:%zx", rb->w_offset, rb->r_offset, rb->size);
      ret = sects_parse(indexer->ts_indexer, rb, pa, pa_size);
    }
  } else {
    if (indexer->ts_indexer && indexer->ts_indexer != -1)
      ret = ts_indexer_parse((TS_Indexer_t *)indexer->ts_indexer,
          (TS_Indexer_RingBuffer_t *)rb,
          (TS_Indexer_Pusi_t*)pa,
          pa_size);
  }
  return ret;
}

static int dvr_ts_indexer_init_rb(dvr_indexer_t *indexer, size_t buf, size_t size)
{
  (void)(buf);
  (void)(size);

  indexer->rb.buffer = NULL;

  if (indexer->sec_mode) {
    if (sects_malloc && indexer->ts_indexer != -1) {
      indexer->rb.buffer = sects_malloc(indexer->ts_indexer, indexer->rb.len);
    }
  } else {
    indexer->rb.buffer = (uint8_t *)malloc(indexer->rb.len);
  }
  return indexer->rb.buffer ? 0 : -1;
}

static int dvr_ts_indexer_deinit_rb(dvr_indexer_t *indexer)
{
  if (!indexer->rb.buffer)
    return -1;

  int ret = -1;

  if (indexer->sec_mode) {
    if (sects_free && indexer->ts_indexer != -1 && indexer->rb.buffer) {
      ret = sects_free(indexer->ts_indexer, indexer->rb.buffer);
      indexer->rb.buffer = NULL;
    }
  } else {
    free(indexer->rb.buffer);
    indexer->rb.buffer = NULL;
    ret = 0;
  }
  return ret;
}

#define RESET_SECTS_FUNC_PTRS() do {\
    sects_init = NULL;\
    sects_deinit = NULL;\
    sects_open = NULL;\
    sects_close = NULL;\
    sects_set_video = NULL;\
    sects_parse = NULL;\
    sects_malloc = NULL;\
    sects_free = NULL;\
    sects_map2inj = NULL;\
    sects_set_scb = NULL;\
  } while(0)

static int load_api(dvr_indexer_t *indexer, int sec_mode, int no_init)
{
  indexer->sec_mode = sec_mode;

  if (sec_mode) {
    dl_lock();

    if (!dl) {
      dl = dlopen("libdmx_client.so", RTLD_NOW);
      if (dl) {
        sects_init = dlsym(dl, "SECTS_Init");
        sects_deinit = dlsym(dl, "SECTS_Deinit");
        sects_open = dlsym(dl, "SECTS_OpenSession");
        sects_close = dlsym(dl, "SECTS_CloseSession");
        sects_set_video = dlsym(dl, "SECTS_SetVideoParams");
        sects_parse = dlsym(dl, "SECTS_IndexerParse");
        sects_malloc = dlsym(dl, "SECTS_AllocSecureBuffer");
        sects_free = dlsym(dl, "SECTS_FreeSecureBuffer");
        sects_map2inj = dlsym(dl, "SECTS_Map2InjBuff");
        sects_set_scb = dlsym(dl, "SECTS_SetSCB");
        if (sects_init && sects_deinit && sects_open && sects_close
              && sects_set_video && sects_parse && sects_malloc && sects_free && sects_map2inj) {
          if (!no_init)
            sects_init();
          g_no_init = no_init;
        } else {
          log_err("fail to dlsym SECTS_XXX.");

          RESET_SECTS_FUNC_PTRS();

          dlclose(dl);
          dl = NULL;
        }
      } else {
        log_err("dlopen libdmx_client.so failed.");
      }
    }

    if (dl)
      dl_ref++;

    dl_unlock();
  }
  return 0;
}

static int unload_api(dvr_indexer_t *indexer, int sec_mode)
{
  (void)(indexer);

  if (sec_mode) {
    dl_lock();

    if (dl_ref > 0)
      dl_ref--;

    if (!dl_ref) {
      if (dl) {
        if (!g_no_init && sects_deinit)
          sects_deinit();

        RESET_SECTS_FUNC_PTRS();

        dlclose(dl);
        dl = NULL;
      }
    }

    dl_unlock();
  }
  return 0;
}

dvr_indexer_t *dvr_indexer_open(int sec_mode, size_t rb, size_t size, size_t session)
{
  dvr_indexer_t *indexer = calloc(1, sizeof(dvr_indexer_t));
  if (!indexer)
    return NULL;

  int ret = -1;

  ret = load_api(indexer, sec_mode, session? 1 : 0);

  if (ret) {
    goto err1;
  }

  ret = dvr_ts_indexer_open(indexer, session);

  if (ret == -1) {
    goto err2;
  }

  indexer->rb.buffer = (uint8_t *)rb;
  indexer->rb.len = size;

  indexer->magic = DVR_INDEXER_MAGIC;

  return indexer;

err2:
  unload_api(indexer, sec_mode);

err1:
  free(indexer);
  return NULL;
}

void dvr_indexer_close(dvr_indexer_t *indexer)
{
  if (!indexer || indexer->magic != DVR_INDEXER_MAGIC)
    return;

  int ret = dvr_ts_indexer_deinit_rb(indexer);

  ret = dvr_ts_indexer_close(indexer);

  ret = unload_api(indexer, indexer->sec_mode);

  memset(indexer, 0, sizeof(dvr_indexer_t));

  free(indexer);
}

int dvr_indexer_set_video(dvr_indexer_t *indexer, TS_Indexer_VideoParam_t *param)
{
  if (!indexer || indexer->magic != DVR_INDEXER_MAGIC)
    return -1;

  return dvr_ts_indexer_set_video_params(indexer, param);
}

int dvr_indexer_parse(
        dvr_indexer_t *indexer,
        dvr_indexer_ring_buffer_t *rb,
        dvr_indexer_pusi_t *pa,
        size_t pa_size)
{
  if (!indexer || indexer->magic != DVR_INDEXER_MAGIC)
    return -1;

  return dvr_ts_indexer_parse(indexer, rb, pa, pa_size);
}

size_t dvr_indexer_map2inj(dvr_indexer_t *indexer, size_t sec_buf, size_t len)
{
  if (indexer->sec_mode) {
    if (sects_map2inj && indexer->ts_indexer != -1)
      return sects_map2inj(indexer->ts_indexer, sec_buf, len);
  }
  return sec_buf;
}

int dvr_indexer_set(dvr_indexer_t *indexer, int cmd, void *data, size_t size)
{
  if (!indexer || indexer->magic != DVR_INDEXER_MAGIC)
    return -1;

  int ret = 0;

  switch (cmd) {
    case DVR_INDEXER_CMD_ENC_SCB: {
      dvr_indexer_scb_t *scb = (dvr_indexer_scb_t *)data;

      if (indexer->sec_mode) {
        if (sects_set_scb && indexer->ts_indexer != -1)
          ret = sects_set_scb(indexer->ts_indexer, scb->scb);
      } else {
        //ret = ts_indexer_set_scb((TS_Indexer_t *)indexer->ts_indexer, scb);
      }
      } break;

    default:
      ret = -1;
      break;
  }

  return ret;
}
