/*
* Copyright (c) 2025 Amlogic, Inc. All rights reserved.
*
* This source code is subject to the terms and conditions defined in the
* file 'LICENSE' which is part of this source code package.
*
* Description:
*/

#include <stdlib.h>
#include <string.h>

#include "dvr_types.h"
#include "dvr_tsx_crypt.h"
#include "ca.h"
#include "am_crypt.h"

#define ALGO_AES_ECB 1
#define DEBUG_TESTKEY 1

#define printf(a...) ((void)0)

typedef struct {
  void *cryptor;
} am_cryptor_t;

typedef struct {
  DVR_StreamPid_t *streams;
  int count;
} cryptor_pids_info_t;

static int bypass_crypt(DVR_StreamType_t type)
{
  #define _TYPE(_t) ((_t) >> 24 & 0xFF)
  #define _FMT(_t)  ((_t) & 0x7FFFFF)
  #define _SC(_t)   ((_t) >> 23 & 0x1)

  switch (_TYPE(type)) {
  case DVR_STREAM_TYPE_VIDEO:     /**< Video stream.*/
  case DVR_STREAM_TYPE_AUDIO:     /**< Audio stream.*/
  case DVR_STREAM_TYPE_AD:        /**< AD stream.*/
  case DVR_STREAM_TYPE_SUBTITLE:  /**< Subtitle stream.*/
  case DVR_STREAM_TYPE_TELETEXT:  /**< Teletext stream.*/
  case DVR_STREAM_TYPE_ECM:       /**< ECM stream.*/
  case DVR_STREAM_TYPE_EMM:       /**< EMM stream.*/
    return 0;
  case DVR_STREAM_TYPE_OTHER:     /**< other stream.*/
    return 1;
  default:
    return 0;
  }
  return 0;
}

void *am_crypt_demo_open(const uint8_t *key, const uint8_t *iv, int key_bits)
{
  am_cryptor_t *cryptor = (am_cryptor_t *)malloc(sizeof(am_cryptor_t));
  if (cryptor) {
    memset(cryptor, 0, sizeof(am_cryptor_t));

#if DEBUG_TESTKEY
    if (!key && !iv && key_bits == 1) {
      uint8_t testkey[] = {
          0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
          0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
      key = testkey;
#if ALGO_AES_ECB
      key_bits = 128;
#else
      key_bits = 0;
#endif
    }
#endif

    {
      dvr_tsx_crypt_t *tsx = calloc(1, sizeof(dvr_tsx_crypt_t));
      tsx->algo = CA_ALGO_AES_ECB_CLR_END;
      tsx->key = calloc(1, key_bits / 4);
      memcpy(tsx->key, key, key_bits / 8);
      if (iv)
        memcpy(tsx->key + (key_bits / 8), iv, key_bits / 8);
      tsx->key_len = key_bits / 8;

      tsx->dmx_dev_id = -1;

#if DEBUG_CRYPT
      {
        extern int dvr_prop_read_int(char *, int def);
        int bypass = dvr_prop_read_int("vendor.tv.libdvr.null_crypt", -1);
        if (bypass == 1)
            tsx->key_len = 0;
      }
#endif

      cryptor->cryptor = tsx;
    }
  }
  return cryptor;
}

int am_crypt_demo_close(void *cryptor)
{
  am_cryptor_t *crypt = (am_cryptor_t *)cryptor;

  if (crypt && crypt->cryptor) {

    dvr_tsx_crypt_t *tsx = (dvr_tsx_crypt_t *)crypt->cryptor;

    dvr_tsx_crypt_close(tsx);

    if (tsx->key)
      free(tsx->key);
    free(tsx);

    crypt->cryptor = NULL;
  }

  if (cryptor)
      free(cryptor);
  return 0;
}

int am_crypt_demo_crypt(void* cryptor, uint8_t* dst,
               const uint8_t *src, int *len, int decrypt)
{
  am_cryptor_t *crypt = (am_cryptor_t *)cryptor;
  (void)decrypt;

  if (crypt && crypt->cryptor) {

    dvr_io_t io = {
      .in = (uint64_t)src,
      .in_size = *len,
      .in_type = 0,

      .out = (uint64_t)dst,
      .out_size = *len,
      .out_type = 0,
    };

    int ret = dvr_tsx_crypt((dvr_tsx_crypt_t *)crypt->cryptor, &io);
    //if (ret == DVR_SUCCESS)
      *len = io.out_size;
    //else
    //  *len = 0;

    return (ret == DVR_SUCCESS)? 0 : -1;

  } else {

    *len = 0;
    return -1;
  }

  return 0;
}

int am_crypt_demo_set(void *cryptor, char *what, void *priv)
{
  int crypt_mode = -1;
  int tsx_dev = -1;
  am_cryptor_t *crypt = (am_cryptor_t *)cryptor;

  if (what) {
    if (strcmp(what, "tsx_dev") == 0)
      tsx_dev = *((int*)priv);
    else if (strcmp(what, "enc_pids") == 0)
      crypt_mode = TSX_CRYPT_ENC;
    else if (strcmp(what, "dec_pids") == 0)
      crypt_mode = TSX_CRYPT_DEC_CONFIG_ONLY;
    else if (strcmp(what, "dec_pids_full") == 0)
      crypt_mode = TSX_CRYPT_DEC_FULL;
  } else {
    return -1;
  }

  if (tsx_dev != -1 && crypt && crypt->cryptor) {
    dvr_tsx_crypt_t *tsx = (dvr_tsx_crypt_t *)crypt->cryptor;
    tsx->dmx_dev_id = tsx_dev;
    return 0;
  }

  if (crypt_mode != -1 && crypt && crypt->cryptor) {

    dvr_tsx_crypt_t *tsx = (dvr_tsx_crypt_t *)crypt->cryptor;

    cryptor_pids_info_t *pids = (cryptor_pids_info_t *)priv;
    if (pids && pids->count && pids->count <= 32) {
      int i;
      for (i = 0; i < pids->count; i++) {
        if (!bypass_crypt(pids->streams[i].type)) {
          tsx->pids[i] = pids->streams[i].pid;
          tsx->pids_cnt++;
        }
      }
    }

    tsx->crypt_mode = crypt_mode;

    int ret = dvr_tsx_crypt_open(tsx);
    if (ret != 0) {
      free(crypt->cryptor);
      crypt->cryptor = NULL;
      return -1;
    }

    return 0;
  }

  return -1;
}
