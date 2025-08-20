/*
* Copyright (c) 2025 Amlogic, Inc. All rights reserved.
*
* This source code is subject to the terms and conditions defined in the
* file 'LICENSE' which is part of this source code package.
*
* Description:
*/

#ifndef _DVR_INDEXER_RECORD_H_
#define _DVR_INDEXER_RECORD_H_

#include <stddef.h>
#include <time.h>
#include "dvr_record_inner.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  struct timespec *time_rec_start; /*rec start time*/
  time_t *time_last_store;        /*last store time*/
  int *time_rec_last_valid;        /*rec last time valid*/
  struct timespec *time_rec_last;  /*rec last time*/
} dvr_indexer_stat_context_t;

struct dvr_indexer_rec_blk_s {
  size_t start;   /*start of buf*/
  size_t size;    /*size of buf*/
  size_t w_ptr;   /*write ptr, updated according to indexer*/
  size_t r_ptr;   /*read ptr, updated by write proc*/

  #define BLK_PUSI_ARRAY_SIZE_MAX 400
  dvr_indexer_pusi_t pa[BLK_PUSI_ARRAY_SIZE_MAX];
  int pusi_cnt;

  size_t blk_size;

  size_t last_pusi_cut;   //data written less than pusi declared, due to blk constraint
  size_t last_write_only; //data written without pusi update, when blk < pusi
};

typedef struct dvr_indexer_rec_blk_s dvr_indexer_rec_blk_t;

typedef struct {
  uint64_t addr;
  int size;
  int type;
} dvr_mem_t;

struct dvr_indexer_merge_s {
  //match the PUSI_ARRAY_SIZE_MAX
  #define MERGE_MEM_CNT_MAX 400
  dvr_mem_t bufs[MERGE_MEM_CNT_MAX];
  int cnt;
  int size;

  dvr_indexer_pusi_t pusi[MERGE_MEM_CNT_MAX];
  int pusi_cnt;

  dvr_mem_t out;

  int commit_size;

  int flag;
  #define INDEXER_MERGE_FLAG_PART_MASK 0x3
  #define INDEXER_MERGE_FLAG_1ST_PART 0x1
  #define INDEXER_MERGE_FLAG_2ND_PART 0x2
};

typedef struct dvr_indexer_merge_s dvr_indexer_merge_context_t;


int dvr_indexer_record_read_data(DVR_RecordContext_t *p_ctx, dvr_io_t *io, int timeout);
int dvr_indexer_record_read_data_blocked(DVR_RecordContext_t *p_ctx, dvr_io_t *io, int timeout);

int dvr_indexer_record_parse_data(DVR_RecordContext_t *p_ctx, dvr_io_t *io);

int dvr_indexer_record_save_data(DVR_RecordContext_t *p_ctx, dvr_io_t *io, dvr_indexer_stat_context_t *sctx);
int dvr_indexer_record_save_data_blocked(DVR_RecordContext_t *p_ctx, dvr_io_t *io, dvr_indexer_stat_context_t *sctx, dvr_indexer_rec_blk_t *bctx);

int dvr_indexer_record_find_pid(DVR_RecordContext_t *p_ctx, DVR_RecordSegmentStartParams_t *segment, int *format, int *scrambled);

void dvr_indexer_record_cleanup(DVR_RecordContext_t *p_ctx);

#ifdef __cplusplus
}
#endif

#endif
