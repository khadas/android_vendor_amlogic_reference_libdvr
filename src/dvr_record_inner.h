/*
* Copyright (c) 2025 Amlogic, Inc. All rights reserved.
*
* This source code is subject to the terms and conditions defined in the
* file 'LICENSE' which is part of this source code package.
*
* Description:
*/

#ifndef _DVR_RECORD_INNER_H_
#define _DVR_RECORD_INNER_H_

#include <stdint.h>
#include <stddef.h>
#include <pthread.h>

#include "dvr_types.h"
#include "dvr_crypto.h"
#include "record_device.h"
#include "segment.h"
#include "segment_ops.h"
#include "list.h"
#include "dvr_indexer.h"
#include "dvr_record.h"
#include "dvr_tsx_crypt.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DVR_STORE_INFO_TIME (400)

/**\brief DVR index file type*/
typedef enum {
  DVR_INDEX_TYPE_PCR,                                                   /**< DVR index file use pcr*/
  DVR_INDEX_TYPE_LOCAL_CLOCK,                                           /**< DVR index file use local clock*/
  DVR_INDEX_TYPE_INVALID                                                /**< DVR index file type invalid type*/
} DVR_IndexType_t;

/**\brief DVR record secure mode buffer*/
typedef struct {
  uint32_t addr;                                                        /**< Secure mode record buffer address*/
  uint32_t len;                                                         /**< Secure mode record buffer length*/
} DVR_SecureBuffer_t;

/**\brief DVR record new dmx secure mode buffer*/
typedef struct {
  uint32_t buf_start;                                                   /**< Secure mode record buffer address*/
  uint32_t buf_end;                                                     /**< Secure mode record buffer length*/
  uint32_t data_start;                                                  /**< Secure mode record buffer address*/
  uint32_t data_end;                                                    /**< Secure mode record buffer length*/
} DVR_NewDmxSecureBuffer_t;

struct dvr_indexer_rec_blk_s;

/**\brief DVR record context*/
typedef struct {
  pthread_t                       thread;                               /**< DVR thread handle*/
  Record_DeviceHandle_t           dev_handle;                           /**< DVR device handle*/
  Segment_Handle_t                segment_handle;                       /**< DVR segment handle*/
  DVR_RecordState_t               state;                                /**< DVR record state*/
  char                            location[DVR_MAX_LOCATION_SIZE];      /**< DVR record file location*/
  DVR_RecordSegmentStartParams_t  segment_params;                       /**< DVR record start parameters*/
  DVR_RecordSegmentInfo_t         segment_info;                         /**< DVR record current segment info*/
  size_t                          notification_size;                    /**< DVR record notification size*/
  DVR_RecordEventFunction_t       event_notify_fn;                      /**< DVR record event notify function*/
  void                            *event_userdata;                      /**< DVR record event userdata*/
  //DVR_VodContext_t                vod;                                /**< DVR record vod context*/
  int                             is_vod;                               /**< Indicate current mode is VOD record mode*/
  DVR_CryptoFunction_t            enc_func;                             /**< Encrypt function*/
  void                            *enc_userdata;                        /**< Encrypt userdata*/
  int                             is_secure_mode;                       /**< Record session run in secure pipeline */
  void                            *cryptor;                             /**< Cryptor for encrypted PVR on FTA.*/
  size_t                          last_send_size;                       /**< Last send notify segment size */
  uint32_t                        block_size;                           /**< DVR record block size */
  DVR_Bool_t                      is_new_dmx;                           /**< DVR is used new dmx driver */
  int                             index_type;                           /**< DVR is used pcr or local time */
  DVR_Bool_t                      force_sysclock;                       /**< If ture, force to use system clock as PVR index time source. If false, libdvr can determine index time source based on actual situation*/
  uint64_t                        pts;                                  /**< The newest pcr or local time */
  int                             check_pts_count;                      /**< The check count of pts */
  int                             check_no_pts_count;                   /**< The check count of no pts */
  int                             notification_time;                    /**< DVR record notification time*/
  time_t                          last_send_time;                       /**< Last send notify segment duration */
  loff_t                          guarded_segment_size;                 /**< Guarded segment size in bytes. Libdvr will be forcely stopped to write anymore if current segment reaches this size*/
  size_t                          secbuf_size;                          /**< DVR record secure buffer length*/
  DVR_Bool_t                      discard_coming_data;                  /**< Whether to discard subsequent recording data due to exceeding total size limit too much.*/
  Segment_Ops_t                   segment_ops;
  struct list_head                rec_ctrls;

  dvr_indexer_t                   *indexer;
  int                             indexer_pid;
  int                             indexer_fmt;
  DVR_RecordFlag_t                flags;

  int                             dmx_dev_id;
  /*dev2 is only for cas-tse mode*/
  int                             dmx2_dev_id;
  Record_DeviceHandle_t           dev_handle2;                          /**< DVR device handle2, used only in indexer mode, for cas-non-secure path*/
  int                             dmx2_ringbuf_size;

  size_t                          secbuf;
  size_t                          r_total;

  int                             cas_mode;                          /**< 0:non-cas, 1:cas, 2:cas-sep*/
  struct dvr_indexer_rec_blk_s    *last_bctx;

  dvr_tsx_crypt_t                 tse_crypt;
  int                             tse_dmx_dev_id;

  /*
    Another inner output-buffer for decryption's output,
    as the output-buffer in record_thread with block size may less than the pusi size
  */
  uint8_t                         *out_buf;
  size_t                          out_buf_size;

  struct dvr_indexer_merge_s      *mctx;

  /*
    there will be some time cost in segment changing,
    the segment time should collect this gap as the data is not break.
  */
  int                             last_rec_end_valid;
  int                             last_rec_end_ts_valid;
  struct timespec                 last_rec_end_ts;

  int                             stop_nolost;                          /**< Used to check if next_segment() or stop_segment()*/

  int                             enc_scb_valid;
  int                             enc_scb;
} DVR_RecordContext_t;


#ifdef __cplusplus
}
#endif

#endif

