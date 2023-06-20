/*
* Copyright (c) 2025 Amlogic, Inc. All rights reserved.
*
* This source code is subject to the terms and conditions defined in the
* file 'LICENSE' which is part of this source code package.
*
* Description:
*/

#include <string.h>
#include <stdlib.h>
#include <errno.h>

#include "ca.h"
#include "dmx.h"
#include "aml_key.h"
#include "dvb_utils.h"

#include "dvr_tsx_crypt.h"

#if 1
#define ENC_KEY_PAR CA_KEY_ODD_TYPE
#define ENC_KEY_SCB 3
#else
#define ENC_KEY_PAR CA_KEY_00_TYPE
#define ENC_KEY_SCB 0
#endif

typedef struct {
  int ca_fd;
  int key_fd;

  int pids_ca_idx[32];
  int key_idx[6];
} tsx_config_t;

#include <sys/ioctl.h>
#include <fcntl.h>
#include <unistd.h>

static int key_algo(int ca_algo)
{
  int key_algo = KEY_ALGO_CSA2;

  switch (ca_algo) {
    case CA_ALGO_AES_ECB_CLR_END:
    case CA_ALGO_AES_ECB_CLR_FRONT:
    case CA_ALGO_AES_CBC_CLR_END:
    case CA_ALGO_AES_CBC_IDSA:
    case CA_ALGO_CPCM_LSA_MDI_CBC:
    case CA_ALGO_CPCM_LSA_MDD_CBC:
      key_algo = KEY_ALGO_AES;
      break;
    case CA_ALGO_TDES_ECB_CLR_END:
      key_algo = KEY_ALGO_TDES;
      break;
    case CA_ALGO_DES_SCTE41:
    case CA_ALGO_DES_SCTE52:
      key_algo = KEY_ALGO_DES;
      break;
    case CA_ALGO_CSA2:
      key_algo = KEY_ALGO_CSA2;
      break;
    case CA_ALGO_CSA3 :
      key_algo = KEY_ALGO_CSA3;
      break;
    case CA_ALGO_ASA:
      key_algo = KEY_ALGO_ND;
      break;
    case CA_ALGO_ASA_LIGHT:
      key_algo = KEY_ALGO_NDL;
      break;
    case CA_ALGO_S17_ECB_CLR_END:
    case CA_ALGO_S17_ECB_CTS:
      key_algo = KEY_ALGO_S17;
      break;
    default:
      DVR_INFO("tsx_crypt: ca algo:%d error\n", ca_algo);
      break;
  }

  return key_algo;
}

static int key_unset(tsx_config_t *tsxc)
{
  int i;
  for (i = 0; i < 6; i++) {
    if (tsxc->key_idx[i] != -1) {
      ioctl(tsxc->key_fd, KEY_FREE, tsxc->key_idx[i]);
      tsxc->key_idx[i] = -1;
    }
  }
  return 0;
}

static int key_set(tsx_config_t *tsxc, int parity, dvr_tsx_crypt_t *tsx)
{
  int ret = -1;

  struct key_alloc k_alloc = {
    .is_iv = 0,
    .key_index = -1,
  };
  ret = ioctl(tsxc->key_fd, KEY_ALLOC, &k_alloc);
  if (ret != 0) {
    DVR_ERROR("tsx_crypt: %s: key alloc failed. err:%d:%s", __func__, errno, strerror(errno));
    return -1;
  }

  tsxc->key_idx[parity] = k_alloc.key_index;

  struct key_config k_config = {
    .key_userid = IS_TSX_DECRYPT(tsx->crypt_mode)? DSC_NETWORK : DSC_LOC_ENC,
    .key_algo = key_algo(tsx->algo),
    .key_index = tsxc->key_idx[parity],
    .ext_value = 0,
  };
  ret = ioctl(tsxc->key_fd, KEY_CONFIG, &k_config);
  if (ret != 0) {
    DVR_ERROR("tsx_crypt: %s: key config failed. err:%d:%s", __func__, errno, strerror(errno));
    return -1;
  }

  struct key_descr k_desc = {
    .key_index = tsxc->key_idx[parity],
    .key_len = tsx->key_len,
  };
  memcpy(k_desc.key, tsx->key, tsx->key_len);
  ret = ioctl(tsxc->key_fd, KEY_SET, &k_desc);
  if (ret != 0) {
    DVR_ERROR("tsx_crypt: %s: key set failed. err:%d:%s", __func__, errno, strerror(errno));
    return -1;
  }

  DVR_INFO("tsx_crypt: %s: key(%d): par(%d), algo(%d), userid(%d)", __func__,
      tsxc->key_idx[parity],
      parity,
      k_config.key_algo,
      k_config.key_userid);

  return 0;
}

static int ca_set(tsx_config_t *tsxc, int id, uint16_t pid, int parity, dvr_tsx_crypt_t *tsx)
{
  int ret = -1;

  struct ca_sc2_descr_ex desc = {
    .cmd = CA_ALLOC,
    .params.alloc_params.pid = pid,
    .params.alloc_params.algo = tsx->algo,
    .params.alloc_params.dsc_type = tsx->crypt_mode? CA_DSC_COMMON_TYPE : CA_DSC_TSE_TYPE,
    .params.alloc_params.ca_index = -1,
  };
  ret = ioctl(tsxc->ca_fd, CA_SC2_SET_DESCR_EX, &desc);
  if (ret != 0) {
    DVR_ERROR("tsx_crypt: %s: ca alloc failed. err:%d/%s", __func__, errno, strerror(errno));
    return -1;
  }

  tsxc->pids_ca_idx[id] = desc.params.alloc_params.ca_index;

  struct ca_sc2_descr_ex desc2 = {
    .cmd = CA_KEY,
    .params.key_params.ca_index = tsxc->pids_ca_idx[id],
    .params.key_params.parity = parity,
    .params.key_params.key_index = tsxc->key_idx[parity],
  };
  ret = ioctl(tsxc->ca_fd, CA_SC2_SET_DESCR_EX, &desc2);
  if (ret != 0) {
    DVR_ERROR("tsx_crypt: %s: ca set key failed. err:%d:%s", __func__, errno, strerror(errno));
    return -1;
  }

  DVR_INFO("tsx_crypt: %s: ca(%d): pid(%#x), (%s), algo(%d), par(%d), key(%d)", __func__,
      desc2.params.key_params.ca_index,
      pid,
      (desc.params.alloc_params.dsc_type == CA_DSC_TSE_TYPE)? "tse" : "tsn",
      tsx->algo,
      desc2.params.key_params.parity,
      desc2.params.key_params.key_index);

  struct ca_sc2_descr_ex desc3 = {
    .cmd = CA_SET_SCB,
    .params.scb_params.ca_index = tsxc->pids_ca_idx[id],
    .params.scb_params.ca_scb_as_is = 0,
    .params.scb_params.ca_scb = IS_TSX_DECRYPT(tsx->crypt_mode)? 0 : ENC_KEY_SCB,
  };
  ret = ioctl(tsxc->ca_fd, CA_SC2_SET_DESCR_EX, &desc3);
  if (ret != 0) {
    DVR_ERROR("tsx_crypt: %s: ca set scb failed. err:%d:%s", __func__, errno, strerror(errno));
    return -1;
  }

  return 0;
}

static void tsx_deconfig(tsx_config_t *tsxc)
{
  int i;

  if (tsxc->ca_fd != -1) {
    close(tsxc->ca_fd);
  }

  if (tsxc->key_fd != -1) {
    key_unset(tsxc);
    close(tsxc->key_fd);
  }

  tsxc->ca_fd = -1;
  tsxc->key_fd = -1;
}

static int tsx_config(dvr_tsx_crypt_t *tsx)

{
  int ret = -1;
  tsx_config_t *tsxc = (tsx_config_t *)tsx->priv;

  #ifndef offsetof
  #define offsetof(TYPE, MEMBER) ((size_t) &((TYPE *)0)->MEMBER)
  #endif

  /*assign all fd/idx with invalid value "-1"*/
  memset((char *)tsxc + offsetof(tsx_config_t, ca_fd),
    0xff,
    sizeof(tsx_config_t) - offsetof(tsx_config_t, ca_fd));

  char dmx[64];
  snprintf(dmx, 63, "/dev/dvb0.ca%d", tsx->dmx_dev_id);
  tsxc->ca_fd = open(dmx, O_RDWR);

  if (tsxc->ca_fd == -1) {
    DVR_ERROR("tsx_crypt: %s: open [%s] failed. err:%d/%s", __func__, dmx, errno, strerror(errno));
    return -1;
  }

  tsxc->key_fd = open("/dev/key", O_RDWR);

  if (tsxc->key_fd == -1) {
    DVR_ERROR("tsx_crypt: %s: open /dev/key failed. err:%d/%s", __func__, errno, strerror(errno));
    goto fail;
  }

  ret = key_set(tsxc, IS_TSX_DECRYPT(tsx->crypt_mode)? ENC_KEY_PAR : CA_KEY_00_TYPE, tsx);
  if (ret != 0) {
    DVR_ERROR("tsx_crypt: %s: key_set failed.", __func__);
    goto fail;
  }

  int i = 0;
  for (i = 0; i < tsx->pids_cnt; i++) {
    ret = ca_set(tsxc, i, tsx->pids[i], IS_TSX_DECRYPT(tsx->crypt_mode)? ENC_KEY_PAR : CA_KEY_00_TYPE, tsx);
    if (ret == -1) {
      DVR_ERROR("tsx_crypt: %s: ca_set failed.", __func__);
      goto fail;
    }
  }

  DVR_INFO("tsx_crypt: %s done on dmx[%d].", __func__, tsx->dmx_dev_id);
  return 0;

fail:
  DVR_INFO("tsx_crypt: %s failed on dmx[%d].", __func__, tsx->dmx_dev_id);
  tsx_deconfig(tsxc);
  return -1;
}

int dvr_tsx_crypt_open(dvr_tsx_crypt_t *tsx)
{
  int ret = DVR_FAILURE;

  if (record_device_is_valid_handle(tsx->dev_inject))
    return DVR_FAILURE;

  if (tsx->crypt_mode != TSX_CRYPT_DEC_CONFIG_ONLY) {

    dvb_set_demux_source(tsx->dmx_dev_id,
        (tsx->secure? DVB_DEMUX_SECSOURCE_DMA0 : DVB_DEMUX_SOURCE_DMA0) + tsx->dmx_dev_id);

    Record_DeviceOpenParams_t dev_open_params;
    memset((void *)&dev_open_params, 0, sizeof(dev_open_params));
    dev_open_params.dmx_dev_id = tsx->dmx_dev_id;
    dev_open_params.buf_size = tsx->flush_size;
    dev_open_params.ringbuf_size = tsx->ringbuf_size;
    dev_open_params.force_fta = 1;
    dev_open_params.ext_mode = REC_DEV_EXT_TSX;

    ret = record_device_open(&tsx->dev_inject, &dev_open_params);
    if (ret != DVR_SUCCESS) {
      DVR_ERROR("%s, open inject devices failed", __func__);
      return DVR_FAILURE;
    }

    dev_open_params.ext_mode = 0;
    ret = record_device_open(&tsx->dev_read, &dev_open_params);
    if (ret != DVR_SUCCESS) {
      DVR_ERROR("%s, open read devices failed", __func__);
      return DVR_FAILURE;
    }

    ret = record_device_add_pid(tsx->dev_read, 0x2000);
    if (ret != DVR_SUCCESS) {
      DVR_ERROR("%s, record add pid 0x2000 failed", __func__);
      return DVR_FAILURE;
    }

    ret = record_device_start(tsx->dev_read);
    if (ret != DVR_SUCCESS) {
      DVR_ERROR("%s, record start failed", __func__);
      return DVR_FAILURE;
    }
  }

  if (tsx->crypt_mode != TSX_CRYPT_ENC_DATA_ONLY
      && tsx->key && tsx->key_len) {

    tsx_config_t *tsxc = (tsx_config_t *)calloc(1, sizeof(tsx_config_t));
    if (!tsxc)
      return DVR_FAILURE;

    tsx->priv = tsxc;

    ret = tsx_config(tsx);
    if (ret != 0) {
      DVR_ERROR("%s: failed.", __func__);
      free(tsxc);
      tsx->priv = NULL;
      if (tsx->crypt_mode != TSX_CRYPT_DEC_CONFIG_ONLY) {
        record_device_close(tsx->dev_inject);
        tsx->dev_inject = NULL;
        record_device_stop(tsx->dev_read);
        record_device_close(tsx->dev_read);
        tsx->dev_read = NULL;
      }
      return DVR_FAILURE;
    }

    if (tsx->key_len >= 8) {
        DVR_INFO("%s: key(%d)[0..7]: %02x %02x %02x %02x - %02x %02x %02x %02x", __func__,
            tsx->key_len,
            tsx->key[0], tsx->key[1],
            tsx->key[2], tsx->key[3],
            tsx->key[4], tsx->key[5],
            tsx->key[6], tsx->key[7]);
    }

    if (tsx->key_len >= 16) {
        DVR_INFO("%s: key(%d)[8..F]: %02x %02x %02x %02x - %02x %02x %02x %02x", __func__,
            tsx->key_len,
            tsx->key[8], tsx->key[9],
            tsx->key[10], tsx->key[11],
            tsx->key[12], tsx->key[13],
            tsx->key[14], tsx->key[15]);
    }
  }

  DVR_INFO("%s done.", __func__);
  return DVR_SUCCESS;
}

#define DUMP 0
#if DUMP
extern int dump(char *, void *, size_t);
extern void dump_close(char *);
#endif

int dvr_tsx_crypt(dvr_tsx_crypt_t *tsx, dvr_io_t *io)
{
  int ret = -1;

  if (record_device_is_valid_handle(tsx->dev_inject)) {
    void *p = (void *)io->in;
    size_t l = io->in_size;

    if (io->in_type) {//sec
      struct dmx_sec_ts_data sdata = {
        .buf_start = (uint32_t)io->in,
        .buf_end = (uint32_t)io->in + io->in_size,
      };
      p = &sdata;
      l = sizeof(sdata);
      ret = record_device_write(tsx->dev_inject, p, l, 1000);

    } else {

      ret = record_device_write(tsx->dev_inject, p, l, 1000);
    }
    int d = 0;
#if DUMP
    d = dump("inj.ts", (void *)io->in, io->in_size);
#endif
    DVR_INFO("xxx wr:%#x@%p, %#x, dump:%x", l, p, ret, d);

    if (ret == l) {
      int got = 0;
      struct timespec start;
      int timeout = 1000;
      int wait = timeout;

      clock_gettime(CLOCK_MONOTONIC, &start);

again:
      ret = record_device_read(tsx->dev_read, (void *)(io->out + got), io->out_size - got, wait);
      if (ret == DVR_FAILURE)
        return ret;
#if DUMP
      d = dump("read.ts", (void *)(io->out + got), ret);
#endif
      if (ret > 0)
        got += ret;

      DVR_INFO("xxx rd:%#x@%#llx, act:%#x, dump:%x", io->out_size, io->out, got, d);

      if (got < io->in_size) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        int t_lost = ((now.tv_sec*1000 + now.tv_nsec/1000000) - (start.tv_sec*1000 + start.tv_nsec/1000000));
        wait = timeout - t_lost;

        if (wait > 0) {
          //DVR_INFO("xxx again: wait:%d", wait);
          goto again;
        }
      }

      if (got == io->in_size)
        return DVR_SUCCESS;
    }
  } else {
    /*null crypt?*/
    DVR_INFO("xxx null copy: %#x", io->out_size);
    memcpy((void *)io->out, (void *)io->in, io->out_size);
  }

  return DVR_FAILURE;
}

int dvr_tsx_crypt_close(dvr_tsx_crypt_t *tsx)
{
  int ret = DVR_SUCCESS;

#if DUMP
  dump_close("inj.ts");
  dump_close("read.ts");
#endif

  if (record_device_is_valid_handle(tsx->dev_read)) {
    ret = record_device_stop(tsx->dev_read);
    ret = record_device_close(tsx->dev_read);
    DVR_INFO("dvr tsx close read device");
  }

  if (record_device_is_valid_handle(tsx->dev_inject)) {
    ret = record_device_close(tsx->dev_inject);
    DVR_INFO("dvr tsx close inject device");
  }

  if (tsx->priv) {
    tsx_config_t *tsxc = (tsx_config_t *)tsx->priv;
    tsx_deconfig(tsxc);
    free(tsxc);
  }

  DVR_INFO("%s done.", __func__);
  return ret;
}
