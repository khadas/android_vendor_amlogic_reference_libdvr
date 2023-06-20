/*
* Copyright (c) 2025 Amlogic, Inc. All rights reserved.
*
* This source code is subject to the terms and conditions defined in the
* file 'LICENSE' which is part of this source code package.
*
* Description:
*/

#ifndef _DVR_INDEXER_PLAYBACK_INNER_H_
#define _DVR_INDEXER_PLAYBACK_INNER_H_

#include <stddef.h>

#include "dvr_indexer_playback.h"

#ifdef __cplusplus
extern "C" {
#endif


int dvr_indexer_playback_fffb_start(dvr_indexer_fffb_ctx_t *ctx, uint64_t seg, int time);

void dvr_indexer_playback_fffb_stop(dvr_indexer_fffb_ctx_t *ctx);

/*ret: -1=miss, 0=pass, 1=hit*/
int dvr_indexer_playback_fffb_step(dvr_indexer_fffb_ctx_t *ctx);

int dvr_indexer_playback_fffb_read(dvr_indexer_fffb_ctx_t *ctx,
        dvr_io_t *io,
        int blk,
        int (*decrypt)(void *playback, dvr_io_t *, DVR_CryptoParams_t *),
        int *read_more);

#ifdef __cplusplus
}
#endif

#endif
