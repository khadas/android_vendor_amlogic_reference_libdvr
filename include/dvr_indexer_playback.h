/*
* Copyright (c) 2025 Amlogic, Inc. All rights reserved.
*
* This source code is subject to the terms and conditions defined in the
* file 'LICENSE' which is part of this source code package.
*
* Description:
*/

#ifndef _DVR_INDEXER_PLAYBACK_H_
#define _DVR_INDEXER_PLAYBACK_H_

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  uint32_t time;
  loff_t   offset;
  uint64_t pts;
  int flags;
} dvr_indexer_idx_t;
#define is_frame(_idx)   (((_idx)->flags & 0x1)? 1 : 0)
#define is_frame_i(_idx) (((_idx)->flags & 0x2)? 1 : 0)

struct dvr_indexer_idxes_frag_s {
  struct dvr_indexer_idxes_frag_s *next;
  struct dvr_indexer_idxes_frag_s *prev;
  size_t max;
  size_t cnt;
  dvr_indexer_idx_t idxes[0];
};

typedef struct dvr_indexer_idxes_frag_s dvr_indexer_idxes_frag_t;

#define frag_init(_head, _max)\
  (((_head)->max = max) && ((_head)->next = (_head)) && ((_head)->prev = (_head)))
#define frag_iter_valid(_head, _frag) ((_frag) != (_head))

typedef struct {
  dvr_indexer_idxes_frag_t *frags;
  size_t cnt;

  uint32_t dur;
  loff_t size;
  uint64_t seg;

  /*
    to track the idx file.
  */
  loff_t parsed_pos;

} dvr_indexer_seg_idxes_t;
#define idxes_loaded(_idxes) ((_idxes)->cnt)

typedef struct {
  int segi;
  dvr_indexer_idxes_frag_t *frag;
  int pos;/*position in the frag*/
} dvr_indexer_anchor_t;
#define reset_anchor(_a)  ((_a)->segi = -1)
#define anchor_valid(_a)  ((_a)->segi != -1)


typedef struct {
  pthread_mutex_t lock;

  int pad;

  //TODO: fix for small segment,
  //TODO: which size is similar or smaller than keyframe duration
  char *seg_location;
  dvr_indexer_seg_idxes_t seg_idxes[2]; /*idx list of curr/next segment*/
  int idxes_inited;

  int t_dec;                            /*time of decoding*/

  uint32_t t_start;                     /*time of the fffb start*/

  /*anchor in seg_idxes*/
  dvr_indexer_anchor_t anchor_start;/*start*/

  dvr_indexer_anchor_t anchor_last;/*last*/

  dvr_indexer_anchor_t anchor_step;/*step*/

  dvr_indexer_anchor_t anchor_size;/*size*/

  dvr_indexer_anchor_t anchor_next;/*next*/

  int last_miss;

  int step_size;

  void *buf;
  int read_size;
  int output;

  float speed;
  float last_speed;
  #define _INVALID_SPEED 1000.0f

  int block_size;

  /*the upper playback handle*/
  void *playback;

  /*
    notify to request preparing correct segment_handle and other segment status
  */
  int (*request_segment_data)(void *playback, uint64_t iseg, loff_t offset, void *buf, size_t size, int full);

  /*
    return the seg id, UINT64_MAX for error.
    dir: -1 for backward next, 1 for forward next, 0 to check the iseg
  */
  uint64_t (*segment_ready)(void *playback, uint64_t iseg, int dir);

  /*
    check if segment status has been updated.
    return 1:changed, 0:not changed, -1:disappeared
    last_dur: last file duration seen
  */
  int (*segment_changed)(void *playback, uint64_t iseg, uint32_t last_dur);

  /*current seg/off*/
  uint64_t seg;
  loff_t offset;
  /*current read*/
  int read_curr;
  int output_curr;

} dvr_indexer_fffb_ctx_t;

#ifdef __cplusplus
}
#endif

#endif
