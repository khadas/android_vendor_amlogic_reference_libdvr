/*
 * Copyright (c) 2020 Amlogic, Inc. All rights reserved.
 *
 * This source code is subject to the terms and conditions defined in the
 * file 'LICENSE' which is part of this source code package.
 *
 * ts_indexer.h
 */

#ifndef _TS_INDEXER_H_
#define _TS_INDEXER_H_

#include <inttypes.h>

#include "dvr_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**\brief ts indexer video stream format*/
typedef enum {
  TS_INDEXER_VIDEO_FORMAT_MPEG2, /**< MPEG2*/
  TS_INDEXER_VIDEO_FORMAT_H264,  /**< H264*/
  TS_INDEXER_VIDEO_FORMAT_HEVC,  /**< HEVC*/
  TS_INDEXER_VIDEO_FORMAT_INVALID/**< Invalid*/
} TS_Indexer_StreamFormat_t;

/**\brief TSIndexer flags*/
enum {
  TS_INDEXER_INDEX_PUSI   = 0x01,
  TS_INDEXER_INDEX_IFRAME = 0x02,
  TS_INDEXER_INDEX_PTS    = 0x04,
  TS_INDEXER_INDEX_SCRAMBLE = 0x08,
};

/**Stream Parser state.*/
typedef enum {
  TS_INDEXER_STATE_INIT,        /**< Init state.*/
  TS_INDEXER_STATE_TS_START,    /**< TS header state with start_indicator==1.*/
  TS_INDEXER_STATE_PES_HEADER,  /**< PES header state.*/
  TS_INDEXER_STATE_PES_PTS,     /**< PES pts state.*/
  TS_INDEXER_STATE_PES_I_FRAME  /**< PES I-frame state.*/
} TS_Indexer_State_t;

/**TS indexer PUSI state.*/
typedef enum {
  TS_INDEXER_PUSI_NONE,        /**< PUSI Init state.*/
  TS_INDEXER_PUSI_PARSING,     /**< PUSI Parsing state.*/
  TS_INDEXER_PUSI_DONE,        /**< PUSI Parse done state.*/
  TS_INDEXER_PUSI_INVALID      /**< PUSI Invalid state.*/
} TS_Indexer_Pusi_State_t;

/**TS indexer ringbuffer.*/
typedef struct {
  union {
    uint8_t *buffer;              /**< Ring buffer's address.*/
    uint64_t dummy;
    };
  uint64_t len;                   /**< Ring buffer's length.*/
  uint64_t w_offset;              /**< Ring buffer's write offset.*/
  uint64_t r_offset;              /**< Ring buffer's read offset.*/
  uint64_t size;                  /**< Ring buffer's data length.*/
} TS_Indexer_RingBuffer_t;

/**PUSI.*/
typedef struct {
  uint64_t start;                  /**< Start position of PUSI.*/
  uint64_t end;                    /**< End position of PUSI.*/
  int flags;                       /**< SECTS_INDEX_PUSI etc.*/
  uint64_t pts;                    /**< Pts of the PUSI.*/
  TS_Indexer_Pusi_State_t state;   /**< index valid flag*/
} TS_Indexer_Pusi_t;

/**TS indexer video parameter*/
typedef struct {
  uint16_t pid;
  TS_Indexer_StreamFormat_t format;
  int only_report_idr_iframe;
} TS_Indexer_VideoParam_t;

/**TS indexer.*/
typedef struct TS_Indexer_s TS_Indexer_t;
#define MAX_PES_CACHE_LEN (188+16)

/**PES parser.*/
typedef struct {
  uint64_t  pts;                        /**< The a/v PTS.*/
  uint64_t  offset;                     /**< The current offset.*/
  uint8_t   data[MAX_PES_CACHE_LEN];    /**< The PES data.*/
  int       len;                        /**< The length of PES data`.*/
  TS_Indexer_State_t state;             /**< The stream state.*/
} PESParser;

/**TS parser.*/
typedef struct {
  int                           pid;    /**< The a/v PID.*/
  TS_Indexer_StreamFormat_t     format; /**< The a/v format.*/
  int                           only_report_idr_iframe; /**The idr iframe report flag.*/
  PESParser                     PES;    /**< The PES parser.*/
  uint64_t                      offset;   /**< The offset of packet with start indicator.*/
} TSParser;

/**TS indexer.*/
struct TS_Indexer_s {
  TSParser                  video_parser;   /**< The video parser.*/
  TSParser                  audio_parser;   /**< The audio parser.*/
  uint64_t                  offset;         /**< The current offset.*/
  union {
  TS_Indexer_RingBuffer_t   *ringbuffer;    /**< The ringbuffer.*/
  uint64_t dummy;
  };
  union {
  TS_Indexer_Pusi_t         *pusi;          /**< The PUSI list*/
  uint64_t dummy2;
  };
  int                       pusi_cur_idx;   /**< The PUSI current index*/
  int                       pusi_max_cnt;   /**< The PUSI count*/
};

/**
 * Initialize the TS indexer.
 * \param ts_indexer The TS indexer to be initialized.
 * \retval 0 On success.
 * \retval -1 On error.
 */
int ts_indexer_init (TS_Indexer_t *ts_indexer);

/**
 * Release the TS indexer.
 * \param ts_indexer The TS indexer to be released.
 * \retval 0 On success.
 * \retval -1 On error.
 */
void ts_indexer_destroy (TS_Indexer_t *ts_indexer);

/**
 * Set the video param.
 * \param ts_indexer The TS indexer.
 * \param video_param The video parameter.
 * \retval 0 On success.
 * \retval -1 On error.
 */
int ts_indexer_set_video_param (TS_Indexer_t *ts_indexer, TS_Indexer_VideoParam_t *video_param);

/**
 * Set the audio PID.
 * \param ts_indexer The TS indexer.
 * \param pid The audio PID.
 * \retval 0 On success.
 * \retval -1 On error.
 */
int ts_indexer_set_audio_pid (TS_Indexer_t *ts_indexer, int pid);

/**
 * Parse the TS stream and generate the index data.
 * \param ts_indexer The TS indexer.
 * \param ringbuf The TS ring buffer.
 * \param pusi The PUSI list
 * \param pusi_max_cnt The maximum PUSI count
 * \return The left TS data length of bytes.
 */
int ts_indexer_parse (
    TS_Indexer_t *ts_indexer,
    TS_Indexer_RingBuffer_t *ringbuf,
    TS_Indexer_Pusi_t *pusi,
    int pusi_max_cnt);

#ifdef __cplusplus
}
#endif

#endif /*_TS_INDEXER_H_*/

