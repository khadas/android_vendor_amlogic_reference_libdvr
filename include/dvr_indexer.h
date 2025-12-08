/*
* Copyright (c) 2025 Amlogic, Inc. All rights reserved.
*
* This source code is subject to the terms and conditions defined in the
* file 'LICENSE' which is part of this source code package.
*
* Description:
*/

#ifndef _DVR_INDEXER_H_
#define _DVR_INDEXER_H_

#include <stdint.h>
#include "ts_indexer.h"

#ifdef __cplusplus
extern "C" {
#endif

#define dvr_indexer_ring_buffer_t TS_Indexer_RingBuffer_t
#define dvr_indexer_pusi_t TS_Indexer_Pusi_t
#define dvr_indexer_video_param_t TS_Indexer_VideoParam_t

typedef struct {
  int magic;
  #define DVR_INDEXER_MAGIC 0x11223344

  int sec_mode;

  size_t ts_indexer;

  dvr_indexer_ring_buffer_t rb;

  #define PUSI_ARRAY_SIZE_MAX 200
  dvr_indexer_pusi_t pa[PUSI_ARRAY_SIZE_MAX];

  dvr_indexer_video_param_t vparam;

  int data_recorded;

} dvr_indexer_t;

#define dvr_indexer_get_pusi_size(_idxer, _pusi) \
  (((_pusi)->end > (_pusi)->start)?\
    (_pusi)->end - (_pusi)->start + 1 : (_idxer)->rb.len - (_pusi)->start + (_pusi)->end + 1)

#define dvr_indexer_get_pusi_size2(_idxer, _pusi, _psize1, _psize2) do {\
  if ((_pusi)->end > (_pusi)->start) { *(_psize1) = (_pusi)->end - (_pusi)->start + 1; *(_psize2) = 0; } \
  else { *(_psize1) = (_idxer)->rb.len - (_pusi)->start; *(_psize2) = (_pusi)->end + 1; } \
} while (0)

dvr_indexer_t *dvr_indexer_open(int sec_mode, size_t buf, size_t size, size_t indexer_session);

void dvr_indexer_close(dvr_indexer_t *);

int dvr_indexer_set_video(dvr_indexer_t *indexer, dvr_indexer_video_param_t *param);

int dvr_indexer_init_ring_buffer(dvr_indexer_t *indexer, size_t buf, size_t size);

int dvr_indexer_parse(
        dvr_indexer_t *indexer,

        /*I/O static ringbuffer per indexer*/
        dvr_indexer_ring_buffer_t *rb,

        /*I/O static pusi array per indexer*/
        dvr_indexer_pusi_t *pa,

        /*size of the pusi array*/
        size_t pa_size);

size_t dvr_indexer_map2inj(dvr_indexer_t *indexer, size_t sec_buf, size_t len);

#define dvr_indexer_sec_mode(_p_indexer) (_p_indexer->sec_mode)
#define dvr_indexer_pid(_p_indexer) (_p_indexer->pid)
#define dvr_indexer_fmt(_p_indexer) (_p_indexer->fmt)

#define DVR_INDEXER_CMD_ENC_SCB 0x1
typedef struct {
  int          scb;
  uint16_t     pids[DVR_MAX_RECORD_PIDS_COUNT];
} dvr_indexer_scb_t;

int dvr_indexer_set(dvr_indexer_t *indexer, int cmd, void *data, size_t size);

#ifdef __cplusplus
}
#endif

#endif
