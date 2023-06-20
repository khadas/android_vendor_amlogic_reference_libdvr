/*
* Copyright (c) 2025 Amlogic, Inc. All rights reserved.
*
* This source code is subject to the terms and conditions defined in the
* file 'LICENSE' which is part of this source code package.
*
* Description:
*/

#ifndef _DVR_TSX_CRYPT_H_
#define _DVR_TSX_CRYPT_H_

#include <stddef.h>
#include "dvr_types.h"
#include "record_device.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  int dmx_dev_id;
  int flush_size;
  int ringbuf_size;
  int secure;


  int algo;
  uint8_t *key;
  int key_len;

  int crypt_mode;
  #define TSX_CRYPT_ENC             0x0
  #define TSX_CRYPT_ENC_DATA_ONLY   0x1
  #define TSX_CRYPT_DEC_FULL        0x100
  #define TSX_CRYPT_DEC_CONFIG_ONLY 0x101
  #define IS_TSX_DECRYPT(_mode)     ((_mode) & 0x100)

  uint16_t pids[32];
  int pids_cnt;

  Record_DeviceHandle_t dev_inject;
  Record_DeviceHandle_t dev_read;

  void *priv;
} dvr_tsx_crypt_t;

int dvr_tsx_crypt_open(dvr_tsx_crypt_t *tsx);
int dvr_tsx_crypt(dvr_tsx_crypt_t *tsx, dvr_io_t *io);
int dvr_tsx_crypt_close(dvr_tsx_crypt_t *tsx);

#ifdef __cplusplus
}
#endif

#endif
