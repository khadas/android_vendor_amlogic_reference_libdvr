/*
* Copyright (c) 2025 Amlogic, Inc. All rights reserved.
*
* This source code is subject to the terms and conditions defined in the
* file 'LICENSE' which is part of this source code package.
*
* Description:
*/

#include <string.h>
#include <unistd.h>

#include "dvr_types.h"
#include "record_device.h"
#include "dvr_crypto.h"
#include "am_crypt.h"
#include "dvr_record_inner.h"

#include "dvr_indexer_record.h"
#include "dvr_tsx_crypt.h"

#define INDEXER_PB_LOG_TAG "libdvr-rec-indexer"
#define log_inf(...) DVR_LOG_PRINT(LOG_LV_INFO, INDEXER_PB_LOG_TAG, __VA_ARGS__)
#define log_err(...) DVR_LOG_PRINT(LOG_LV_ERROR, INDEXER_PB_LOG_TAG, __VA_ARGS__)


#define SEG_CALL_INIT(_ops) Segment_Ops_t *ops = (_ops)
#define SEG_CALL_RET_VALID(_name, _args, _ret, _def_ret) do {\
    if (ops->segment_##_name)\
      (_ret) = ops->segment_##_name _args;\
    else\
      (_ret) = (_def_ret);\
  } while(0);
#define SEG_CALL_RET(_name, _args, _ret) SEG_CALL_RET_VALID(_name, _args, _ret, _ret)
#define SEG_CALL(_name, _args) do {\
    if (ops->segment_##_name)\
        ops->segment_##_name _args;\
  } while(0)
#define SEG_CALL_IS_VALID(_name) (!!ops->segment_##_name)


#define recorder_running_nolost(_r_ctx)\
  ((_r_ctx)->state == DVR_RECORD_STATE_STARTED\
    || (_r_ctx)->stop_nolost == 1\
    /* || (_r_ctx)->state == DVR_RECORD_STATE_PAUSE*/)



static int dvr_indexer_record_read_secure(DVR_RecordContext_t *p_ctx, Record_DeviceHandle_t dev, dvr_io_t *io, int timeout)
{
  (void)(timeout);

  int len = -1;
  DVR_SecureBuffer_t secure_buf = {0, io->in_size};

  if (p_ctx->is_new_dmx) {
    /* We resolve the below invoke for dvbcore to be under safety status */
    /* To consume only*/
    DVR_NewDmxSecureBuffer_t new_dmx_secure_buf;
    memset(&new_dmx_secure_buf, 0, sizeof(new_dmx_secure_buf));
    record_device_read(dev, &new_dmx_secure_buf, sizeof(new_dmx_secure_buf), 10);

    /* Read data from secure demux TA */
    len = record_device_read_ext(dev, &secure_buf.addr, &secure_buf.len);
    if (len >= 0)//in case the len is not the actual size read
      len = secure_buf.len;

  } else {
    log_err("indexer mode on old dmx platform is not supported yet.");

    /*188 align*/
    len = record_device_read(dev, &secure_buf, sizeof(secure_buf), 1000);
    if (len >= 0)
      len = secure_buf.len;
  }

  io->out = secure_buf.addr;
  io->out_size = secure_buf.len;
  io->out_type = 1;

  return len;
}

/* return no more than request if (size_req > 0)*/
static int dvr_indexer_record_index_read(DVR_RecordContext_t *p_ctx, Record_DeviceHandle_t dev,
    int size_req, int timeout)
{
  int len = 0;

  if (dvr_indexer_sec_mode(p_ctx->indexer)) {
    /*data in secure*/

    dvr_io_t io;

    memset(&io, 0, sizeof(io));

    io.in_size = size_req;

    len = dvr_indexer_record_read_secure(p_ctx, dev, &io, timeout);
    if (len > 0 && len != DVR_FAILURE) {
      dvr_indexer_ring_buffer_t *rb = &p_ctx->indexer->rb;
      //ATTENTION: [indexer mode] the io.out is wp_offset, not data start ptr.
      //ATTENTION: [indexer mode] the io outputs wp_offset only, no size info.
      rb->w_offset = io.out;
      if (rb->w_offset >= rb->r_offset)
        rb->size = rb->w_offset - rb->r_offset;
      else
        rb->size = rb->len - rb->r_offset + rb->w_offset;

      //log_inf("xxx set wp:%zx, rp:%zx, sz:%zx", rb->w_offset, rb->r_offset, rb->size);
    }

  } else {
    /*data in non-secure*/

    size_t buf_off;
    size_t size;
    dvr_indexer_ring_buffer_t *rb = &p_ctx->indexer->rb;

    buf_off = rb->w_offset;
    if (rb->w_offset >= rb->r_offset) {
      size = rb->len - rb->w_offset;
      rb->size = rb->w_offset - rb->r_offset;
    } else {
      size = rb->r_offset - rb->w_offset;
      rb->size = rb->len - rb->r_offset + rb->w_offset;
    }

    len = record_device_read(dev,
        rb->buffer + buf_off,
        ((size_req > 0) && (size > size_req))? size_req : size,
        timeout);

    rb->size += len;

    if (len < 0 || (len % 188) != 0) {
      return -1;
    }

    rb->w_offset = (rb->w_offset + len) % rb->len;
  }

  return len;
}

static int dvr_indexer_record_read(DVR_RecordContext_t *p_ctx, Record_DeviceHandle_t dev,
    dvr_io_t *io, int secure, int timeout)
{
  int len = 0;

  io->out = io->out_size = io->out_type = 0;

  if (secure) {
    len = dvr_indexer_record_read_secure(p_ctx, dev, io, timeout);
  } else {
    len = record_device_read(dev, (void *)io->in, io->in_size, timeout);
    io->out = io->in;
    io->out_size = (len > 0)? len : 0;
    io->out_type = 0;
  }
  return len;
}

int dvr_indexer_record_read_data(DVR_RecordContext_t *p_ctx, dvr_io_t *io, int timeout)
{
  int len = 0;
  int len2 = 0;

  int blk_mode = p_ctx->flags & DVR_RECORD_FLAG_BLOCKENC;

  /*non-indexed data tracked by "io", indexed data tracked by ringbuffer*/
  io->out_size = io->out_type = 0;

  if (!p_ctx->cas_mode) {
    /*fta*/

    if (blk_mode) {
      int blk_size = p_ctx->block_size;

      while (len < blk_size &&
          (p_ctx->state == DVR_RECORD_STATE_PAUSE || p_ctx->state == DVR_RECORD_STATE_STARTED)) {

        int l = dvr_indexer_record_index_read(p_ctx, p_ctx->dev_handle, blk_size - len, timeout);

        if (l > 0)
          len += l;
        else if (l == 0)
          usleep(20*1000);
      }

    } else {
      len = dvr_indexer_record_index_read(p_ctx, p_ctx->dev_handle, 0, timeout);
    }

  } else if (dvr_indexer_sec_mode(p_ctx->indexer)) {
    /*cas+sec, sec-indexer*/

    if (record_device_is_valid_handle(p_ctx->dev_handle2)) {
      if (!blk_mode) {
        len2 = dvr_indexer_record_read(p_ctx, p_ctx->dev_handle2, io, 0/*non-secure*/, 100);
      } else {
        log_err("CAS+SEP do not support block mode, [%zx] FTA data lost", io->out_size);
      }
    }

    //
    //secure block read
    //
    if (blk_mode) {
      int blk_size = p_ctx->block_size;

      while (len < blk_size &&
          (p_ctx->state == DVR_RECORD_STATE_PAUSE || p_ctx->state == DVR_RECORD_STATE_STARTED)) {

        int l = dvr_indexer_record_index_read(p_ctx, p_ctx->dev_handle, blk_size - len, timeout);

        if (l > 0)
          len += l;
        else if (l == 0)
          usleep(20*1000);
      }

    } else {
      len = dvr_indexer_record_index_read(p_ctx, p_ctx->dev_handle, 0, timeout);
    }

  } else if (p_ctx->cas_mode == 2 && !blk_mode) {
    /*cas+sec, non-sec-indexer?*/

    len2 = dvr_indexer_record_read(p_ctx, p_ctx->dev_handle, io, 1/*secure*/, 100);

    if (record_device_is_valid_handle(p_ctx->dev_handle2))
      len = dvr_indexer_record_index_read(p_ctx, p_ctx->dev_handle2, 0, timeout);

  } else {

    log_err("CAS+SEP do not support block mode");
  }

  if (len < 0 || len2 < 0)
    return -1;

  p_ctx->r_total += len + len2;
  log_inf("R: l1/2(%x/%x), t(%x), stat:%d", len, len2, p_ctx->r_total, p_ctx->state);

  if (blk_mode && len != p_ctx->block_size) {
    if ((p_ctx->state == DVR_RECORD_STATE_PAUSE || p_ctx->state == DVR_RECORD_STATE_STARTED)) {
      log_err("record_read: warning: [block mode] read not in block.");
    } else {
      log_inf("record_read: [block mode] partial read %#x.", len);
    }
  }

  return len + len2;
}

int dvr_indexer_record_parse_data(DVR_RecordContext_t *p_ctx, dvr_io_t *io)
{
  (void)(io);

  return dvr_indexer_parse(p_ctx->indexer,
      &p_ctx->indexer->rb,
      (TS_Indexer_Pusi_t *)(&p_ctx->indexer->pa),
      PUSI_ARRAY_SIZE_MAX);
}

static void prepare_out_buffer(DVR_RecordContext_t *p_ctx, dvr_io_t *io)
{
  if (p_ctx->enc_func || p_ctx->cryptor) {

    if (io->out_size < io->in_size) {
      /*not enough out buf size, use internal buf instead*/
      if (!p_ctx->out_buf || p_ctx->out_buf_size < io->in_size) {
        p_ctx->out_buf = (uint8_t *)realloc(p_ctx->out_buf, io->in_size);
        if (p_ctx->out_buf)
          p_ctx->out_buf_size = io->in_size;
      }

      io->out = (uint64_t)p_ctx->out_buf;
      io->out_size = p_ctx->out_buf_size;
    }
  }
}

#define _ENC(_t)   ((_t) >> 22 & 0x1)
static int is_enc(DVR_RecordContext_t *p_ctx, uint16_t pid)
{
  DVR_RecordSegmentStartParams_t *segment = &p_ctx->segment_params;

  for (int i = 0; i < segment->nb_pids; i++) {
    if (segment->pids[i].pid == pid)
      return _ENC(segment->pids[i].type);
  }

  return 0;
}

static void prepare_in_buffer_for_scb(DVR_RecordContext_t *p_ctx, dvr_io_t *io)
{
  //take care of the FTA data only
  if (io->in_type)
    return;

  if (!p_ctx->enc_scb_valid)
    return;

  static uint8_t scb_map[4] = {0, 0, 0x80, 0xC0};

  int scb = p_ctx->enc_scb & 0x3;
  uint8_t *ptr = (uint8_t *)io->in;
  int pkts = io->in_size / 188;

  int i;
  uint16_t pid;
  for (i = 0; i< pkts; i++) {
    pid = ((ptr[1] & 0x1f) << 8) | ptr[2];
    if (!is_enc(p_ctx, pid))
      continue;

    ptr[3] &= 0x3F;
    ptr[3] |= scb_map[scb];
    ptr += 188;
  }
}

void dvr_indexer_record_cleanup(DVR_RecordContext_t *p_ctx)
{
  if (p_ctx->out_buf_size) {
    if (p_ctx->out_buf) {
      free(p_ctx->out_buf);
      p_ctx->out_buf = NULL;
    }
    p_ctx->out_buf_size = 0;
  }
}

/*in/out: io*/
static int dvr_indexer_record_encrypt_data(DVR_RecordContext_t *p_ctx, dvr_io_t *io)
{
  if (p_ctx->enc_func) {
    /*external encryption*/

    prepare_out_buffer(p_ctx, io);

    prepare_in_buffer_for_scb(p_ctx, io);

    if (p_ctx->flags & DVR_RECORD_FLAG_EXT_TSEENC) {
      /*
        TSE extension enabled, pre-process the encryption for CAS:
        1. pass the data through a pipe, to do the encryption.
        2. contact CAS owner to learn what in enc_func.
      */
      {
        /*map for enc, REQ by TEE*/
        uint64_t in = io->in;
        io->in = dvr_indexer_map2inj(p_ctx->indexer, io->in, io->in_size);
        log_inf("map2inj: %zx@%llx -> %llx", io->in_size, in, io->in);
      }

      /*out_size === in_size*/
      io->out_size = io->in_size;

      int ret = dvr_tsx_crypt(&p_ctx->tse_crypt, io);
      log_inf("tsx_crypt: out:%#x@%llx, ret:%d", io->out_size, io->out, ret);

      /*set the "in" for next sink*/
      io->in = io->out;
      io->in_type = 0;
    }

    DVR_CryptoParams_t crypto_params;

    memset(&crypto_params, 0, sizeof(crypto_params));
    crypto_params.type = DVR_CRYPTO_TYPE_ENCRYPT;
    memcpy(crypto_params.location, p_ctx->location, sizeof(p_ctx->location));
    crypto_params.segment_id = p_ctx->segment_info.id;
    crypto_params.offset = p_ctx->segment_info.size;

    crypto_params.input_buffer.type = io->in_type ? DVR_BUFFER_TYPE_SECURE : DVR_BUFFER_TYPE_NORMAL;

    crypto_params.input_buffer.addr = io->in;
    crypto_params.input_buffer.size = io->in_size;

    crypto_params.output_buffer.type = DVR_BUFFER_TYPE_NORMAL;
    crypto_params.output_buffer.addr = io->out;
    crypto_params.output_buffer.size = io->out_size;

    p_ctx->enc_func(&crypto_params, p_ctx->enc_userdata);

    io->out = crypto_params.output_buffer.addr;
    io->out_size = crypto_params.output_size;
    io->out_type = 0;

  } else if (p_ctx->cryptor) {
    /*internal demo cryptor*/
    /* Encrypt with clear key */

    prepare_out_buffer(p_ctx, io);

    int crypt_len = io->in_size;
    am_crypt_demo_crypt(p_ctx->cryptor, (uint8_t *)io->out, (const uint8_t *)io->in, &crypt_len, 0);

    io->out_size = crypt_len;

  } else {
    //do nothing
    io->out = io->in;
    io->out_size = io->in_size;
  }


  if (io->in_size != io->out_size) {
    log_err("record_encrypt: encrypt fail, in:%zx@%llx out:%zx@%llx",
        io->in_size, io->in, io->out_size, io->out);
  }

  return (io->out_size > 0)? io->out_size : 0;
}

/*in: rb, out:io.out,io2.out*/
static dvr_indexer_pusi_t *dvr_indexer_get_pusi(DVR_RecordContext_t *p_ctx, dvr_io_t *io, dvr_io_t *io2)
{
  int i;

  io->out = io->out_size = 0;
  io2->out = io2->out_size = 0;

  for (i = 0; i < PUSI_ARRAY_SIZE_MAX; i++) {
    if (p_ctx->indexer->pa[i].state == TS_INDEXER_PUSI_DONE) {
      break;
    }
  }

  if (i < PUSI_ARRAY_SIZE_MAX) {
    dvr_indexer_ring_buffer_t *rb = &p_ctx->indexer->rb;
    dvr_indexer_pusi_t *pusi = &p_ctx->indexer->pa[i];

    if (pusi->start == pusi->end
        || pusi->start >= rb->len
        || pusi->end >= rb->len) {
      return NULL;
    }

    if (pusi->end > pusi->start) {
      io->out = (size_t)&rb->buffer[pusi->start];
      io->out_size = pusi->end - pusi->start + 1;
    } else {
      io->out = (size_t)&rb->buffer[pusi->start];
      io->out_size = rb->len - pusi->start;
      io2->out = (size_t)&rb->buffer[0];
      io2->out_size = pusi->end + 1;
    }

    log_inf("pusi[%d]: l1/2(%x/%x), pts(%llx), F(%x), (%llx, %llx)",
        i,
        io->out_size, io2->out_size,
        pusi->pts,
        pusi->flags,
        pusi->start, pusi->end);

    return pusi;
  }

  /*
    if no pusi done,
    move the last PARSING to [0],
    this is ts_indexer's inner logic,
    contact ts_indexer owner before change.
  */
  for (i = 0; i < PUSI_ARRAY_SIZE_MAX; i++) {
    if (p_ctx->indexer->pa[i].state == TS_INDEXER_PUSI_PARSING) {
      break;
    }
  }

  if (i && i < PUSI_ARRAY_SIZE_MAX) {
    dvr_indexer_pusi_t *pp = &p_ctx->indexer->pa[0];
    memcpy(pp, pp + i, sizeof(dvr_indexer_pusi_t));
    memset(pp + i, 0, sizeof(dvr_indexer_pusi_t));
  }

  if (i < PUSI_ARRAY_SIZE_MAX) {
    //log_inf("[ING] pusi[%d]", i);
  }

  log_inf("pusi: no more");

  return NULL;
}

static int block_commit_data(DVR_RecordContext_t *p_ctx, dvr_indexer_rec_blk_t *bctx,
    dvr_io_t *buf, dvr_io_t *buf2,
    dvr_indexer_pusi_t *pusi)
{
  (void)(p_ctx);
  (void)(buf);
  (void)(buf2);

  //update the block offset
  bctx->w_ptr = pusi->end + 1;
  if (bctx->w_ptr >= bctx->size)
    bctx->w_ptr %= bctx->size;

  //save the pusi
  if (bctx->pusi_cnt >= BLK_PUSI_ARRAY_SIZE_MAX) {
    log_err("block pa overflow.");
    return -1;
  }
  memcpy(&bctx->pa[bctx->pusi_cnt], pusi, sizeof(dvr_indexer_pusi_t));
  bctx->pusi_cnt++;

  return 0;
}

static int block_write(DVR_RecordContext_t *p_ctx, dvr_io_t *io,
    dvr_indexer_stat_context_t *sctx, dvr_indexer_rec_blk_t *bctx)
{
  int blk_ready = 0;

  SEG_CALL_INIT(&p_ctx->segment_ops);

  log_inf("blk_wr: w:%#x r:%#x", bctx->w_ptr, bctx->r_ptr);

  if (bctx->w_ptr > bctx->r_ptr) {
    if ((bctx->w_ptr - bctx->r_ptr) >= bctx->blk_size) {
      //block ready
      blk_ready = 1;
    }
  } else if (bctx->w_ptr < bctx->r_ptr) {
    //block ready
    blk_ready = 1;
  }

  if (!blk_ready)
    return 0;

  int len = 0;
  int ret = 0;
  dvr_io_t enc;

  //encrypt block data
  memset(&enc, 0, sizeof(enc));

  enc.in = bctx->start + bctx->r_ptr;
  enc.in_size = bctx->blk_size;
  enc.out = io->out;
  enc.out_size = io->out_size;

  enc.in_type = enc.out_type = dvr_indexer_sec_mode(p_ctx->indexer)? 1 : 0;

  len = dvr_indexer_record_encrypt_data(p_ctx, &enc);

  //write block data
  if (len > 0) {
    SEG_CALL_RET(write, (p_ctx->segment_handle, (void *)enc.out, enc.out_size), ret);
    //log_inf("xxx wr: %x, pusi_cnt:%d, last_cut:%zx, last_wo:%zx", enc.out_size, bctx->pusi_cnt, bctx->last_pusi_cut, bctx->last_write_only);
  }

  //update sctx
  /*update segment statistics*/
  /*update internal state context*/
  {
    p_ctx->segment_info.size += enc.out_size;
    p_ctx->segment_info.nb_packets = p_ctx->segment_info.size/188;

    if (p_ctx->index_type == DVR_INDEX_TYPE_LOCAL_CLOCK) {
      struct timespec now;

      clock_gettime(CLOCK_MONOTONIC, &now);

      p_ctx->segment_info.duration =
          (now.tv_sec*1000 + now.tv_nsec/1000000) -
          (sctx->time_rec_start->tv_sec*1000 + sctx->time_rec_start->tv_nsec/1000000);

      *sctx->time_rec_last = now;
      *sctx->time_rec_last_valid = 1;

      if (*sctx->time_last_store == 0)
        *sctx->time_last_store = p_ctx->segment_info.duration;
    }
  }

  //update block pusi(s)
  /*update meta pts/pusi*/
  if (p_ctx->index_type != DVR_INDEX_TYPE_LOCAL_CLOCK) {
    log_err("support local clock mode only!");
    return -1;
  }

  if (SEG_CALL_IS_VALID(tell_position) && SEG_CALL_IS_VALID(update_pts_with_index)) {
    loff_t pos = 0;

    SEG_CALL_RET(tell_position, (p_ctx->segment_handle), pos);

    loff_t position = pos - enc.out_size;

    int consumed = 0;
    dvr_indexer_pusi_t *pusi = &bctx->pa[consumed];

    while (consumed < bctx->pusi_cnt
        && pusi->start >= bctx->r_ptr
        && pusi->start <= (bctx->r_ptr + bctx->blk_size)) {

      //fix position for blk mode
      if (bctx->last_pusi_cut) {
        if (bctx->last_pusi_cut == -1) {
          //head trash
          position += pusi->start;
        } else {
          //partial pusi
          position += bctx->last_pusi_cut;
        }

        bctx->last_pusi_cut = 0;
      }

      /*last data written without pusi (pusi > blk)*/
      if (bctx->last_write_only) {
          position -= bctx->last_write_only;
          bctx->last_write_only = 0;
      }

      SEG_CALL(update_pts_with_index,
          (p_ctx->segment_handle, p_ctx->segment_info.duration, position, pusi));

      log_inf("W: l(%x), w(%x), pos(%llx), pts(%llx), F(%x), pusi[%d][%llx, %llx]",
          len, ret,
          position, pusi->pts, pusi->flags,
          consumed, pusi->start, pusi->end);

      size_t pusi_size = 0;
      if (pusi->end > pusi->start)
        pusi_size = pusi->end - pusi->start + 1;
      else
        pusi_size = (p_ctx->indexer->rb.len - pusi->start) + pusi->end + 1;

      position += pusi_size;

      pusi = &bctx->pa[++consumed];
    }

    if (position > pos)
      bctx->last_pusi_cut = position - pos;
    else if ((position + enc.out_size) == pos)
      bctx->last_write_only += enc.out_size;

    //remove the consumed pusi(s)
    bctx->pusi_cnt -= consumed;
    if (bctx->pusi_cnt)
      memmove(&bctx->pa[0], &bctx->pa[consumed], bctx->pusi_cnt * sizeof(dvr_indexer_pusi_t));
  }

  /*update bctx read ptr*/
  bctx->r_ptr += bctx->blk_size;
  if (bctx->r_ptr >= bctx->size)
    bctx->r_ptr %= bctx->size;

  /*update record statistics*/
  if ((p_ctx->segment_info.duration - *sctx->time_last_store) > DVR_STORE_INFO_TIME) {
    *sctx->time_last_store = p_ctx->segment_info.duration + DVR_STORE_INFO_TIME;
    time_t duration = p_ctx->segment_info.duration;
    if (p_ctx->index_type == DVR_INDEX_TYPE_LOCAL_CLOCK) {
      // coverity[self_assign]
      SEG_CALL_RET(tell_total_time, (p_ctx->segment_handle), p_ctx->segment_info.duration);
    }
    SEG_CALL(store_info, (p_ctx->segment_handle, &p_ctx->segment_info));
    p_ctx->segment_info.duration = duration;
  }

  return enc.out_size;
}

/*
  Store the data in block mode
  1. add data range with pusi
  2. encrypt and save the data if >= block_size
*/
static int dvr_indexer_record_save_indexed_data_blocked(DVR_RecordContext_t *p_ctx, dvr_io_t *io, dvr_indexer_stat_context_t *sctx, dvr_indexer_rec_blk_t *bctx)
{
  dvr_io_t buf;

  memset(&buf, 0, sizeof(buf));

  buf.in_type = buf.out_type = dvr_indexer_sec_mode(p_ctx->indexer)? 1 : 0;

  dvr_io_t buf2 = buf;

  dvr_indexer_pusi_t *pusi;

  while ((pusi = dvr_indexer_get_pusi(p_ctx, &buf, &buf2))) {

    block_commit_data(p_ctx, bctx, &buf, &buf2, pusi);

    memset(pusi, 0, sizeof(dvr_indexer_pusi_t));
  }

  int size;
  int saved_size = 0;

  while ((size = block_write(p_ctx, io, sctx, bctx)) > 0) {
    saved_size += size;

    if (!recorder_running_nolost(p_ctx))
      break;
  }

  return saved_size;
}

static int save_indexed_data(DVR_RecordContext_t *p_ctx,
    dvr_io_t *buf1,
    dvr_io_t *buf2,
    dvr_indexer_pusi_t *pusi,
    int pusi_cnt,
    dvr_indexer_stat_context_t *sctx)
{
  int len = 0;
  int len2 = 0;
  int ret = 0;
  int ret2 = 0;
  int total = 0;

  SEG_CALL_INIT(&p_ctx->segment_ops);

  if (buf1 && buf1->in_size) {
    len = dvr_indexer_record_encrypt_data(p_ctx, buf1);
    if (len > 0) {
      SEG_CALL_RET(write, (p_ctx->segment_handle, (void *)buf1->out, buf1->out_size), ret);
    }
  }

  if (buf2 && buf2->in_size) {
    len2 = dvr_indexer_record_encrypt_data(p_ctx, buf2);
    if (len2 > 0) {
      SEG_CALL_RET(write, (p_ctx->segment_handle, (void *)buf2->out, buf2->out_size), ret2);
    }
  }

  if (ret > 0 || ret2 > 0) {

    /*update segment statistics*/
    /*update internal state context*/
    {
      if (ret > 0)
        total += ret;
      if (ret2 > 0)
        total += ret2;

      p_ctx->segment_info.size += total;
      p_ctx->segment_info.nb_packets = p_ctx->segment_info.size/188;

      if (p_ctx->index_type == DVR_INDEX_TYPE_LOCAL_CLOCK) {
        struct timespec now;

        clock_gettime(CLOCK_MONOTONIC, &now);

        p_ctx->segment_info.duration =
            (now.tv_sec*1000 + now.tv_nsec/1000000) -
            (sctx->time_rec_start->tv_sec*1000 + sctx->time_rec_start->tv_nsec/1000000);

        *sctx->time_rec_last = now;
        *sctx->time_rec_last_valid = 1;

        if (*sctx->time_last_store == 0)
          *sctx->time_last_store = p_ctx->segment_info.duration;
      }
    }

    /*update meta pts/pusi*/
    if (p_ctx->index_type != DVR_INDEX_TYPE_LOCAL_CLOCK) {
      log_err("support local clock mode only!");
      return -1;
    }

    if (SEG_CALL_IS_VALID(tell_position) && SEG_CALL_IS_VALID(update_pts_with_index)) {

      loff_t pos = 0;
      SEG_CALL_RET(tell_position, (p_ctx->segment_handle), pos);

      loff_t off = 0;
      dvr_indexer_merge_context_t *mctx = p_ctx->mctx;

      int i;
      for (i = 0; i < pusi_cnt; i++) {

        uint64_t s1, s2;
        dvr_indexer_get_pusi_size2(p_ctx->indexer, &pusi[i], &s1, &s2);

        if (s2 && (mctx->flag & INDEXER_MERGE_FLAG_PART_MASK) == INDEXER_MERGE_FLAG_1ST_PART) {
          log_inf("W: l1/2(%x/%x), w1/2(%x:%x), pos(%llx), pts(%llx), F(%x) 1p",
              len, len2, ret, ret2,
              pos - total + off, pusi[i].pts, pusi[i].flags);

          off += s1;

        } else {
          SEG_CALL(update_pts_with_index,
              (p_ctx->segment_handle, p_ctx->segment_info.duration, pos - total + off, &pusi[i]));

          log_inf("W: l1/2(%x/%x), w1/2(%x:%x), pos(%llx), pts(%llx), F(%x)",
              len, len2, ret, ret2,
              pos - total + off, pusi[i].pts, pusi[i].flags);

          if (s2 && (mctx->flag & INDEXER_MERGE_FLAG_PART_MASK) == INDEXER_MERGE_FLAG_2ND_PART)
            off += s2;
          else
            off += s1;
        }
      }

      if (pusi_cnt && total != off) {
        log_err("error: total:%#x off:%#llx", total, off);
      }

      if (!pusi_cnt) {
        log_inf("W: l1/2(%x/%x), w1/2(%x:%x), pos(%llx)",
            len, len2, ret, ret2,
            pos - total);
      }
    }

    /*update record statistics*/
    if ((p_ctx->segment_info.duration - *sctx->time_last_store) > DVR_STORE_INFO_TIME) {
      *sctx->time_last_store = p_ctx->segment_info.duration + DVR_STORE_INFO_TIME;
      time_t duration = p_ctx->segment_info.duration;
      if (p_ctx->index_type == DVR_INDEX_TYPE_LOCAL_CLOCK) {
        // coverity[self_assign]
        SEG_CALL_RET(tell_total_time, (p_ctx->segment_handle), p_ctx->segment_info.duration);
      }
      SEG_CALL(store_info, (p_ctx->segment_handle, &p_ctx->segment_info));
      p_ctx->segment_info.duration = duration;
    }
  }

  if (ret < 0 && ret2 < 0)
    return -1;

  return total;
}


static int save_indexed_data_commit(DVR_RecordContext_t *p_ctx, dvr_indexer_stat_context_t *sctx)
{
  int ret = 0;
  dvr_indexer_merge_context_t *mctx = p_ctx->mctx;

  if (!mctx->cnt)
      return 0;

  dvr_io_t buf = {
    .in = mctx->bufs[0].addr,
    .in_size = mctx->size,
    .in_type = mctx->bufs[0].type,

    .out = mctx->out.addr,
    .out_size = mctx->out.size,
    .out_type = mctx->out.type,
  };

  ret = save_indexed_data(p_ctx, &buf, NULL, mctx->pusi, mctx->pusi_cnt, sctx);

  mctx->cnt = 0;
  mctx->size = 0;

  mctx->pusi_cnt = 0;
  mctx->flag = 0;

  return ret;
}

static int save_indexed_data_merge(DVR_RecordContext_t *p_ctx,
    dvr_io_t *buf1,
    dvr_io_t *buf2,
    dvr_indexer_pusi_t *pusi,
    dvr_indexer_stat_context_t *sctx)
{
  int ret = 0;
  int total = 0;

  dvr_indexer_merge_context_t *mctx = p_ctx->mctx;

  /*
    commit right now:
    case 1. force: buf1 == null && buf2 == null
    case 2. run out of array
    case 3. buffer loop: buf2 != null
    case 4. merge size exceeded: (size + buf1->in_size) > MERGE_SIZE_MAX
    case 5. addr gap: last_buf->addr + last_buf->size + 1 != buf1->in
    case 6. out buffer changed: out.addr != buf1->out || out.size != buf1->out_size
  */

  if (!buf1 && !buf2) {
    log_inf("%s: commit(force)", __func__);
    ret = save_indexed_data_commit(p_ctx, sctx);
    return ret;
  }

  else if (mctx->cnt >= MERGE_MEM_CNT_MAX) {
    log_inf("%s: commit(run out of array)", __func__);

    ret = save_indexed_data_commit(p_ctx, sctx);
    if (ret < 0)
      return ret;
  }

  if (!buf1) {
    log_inf("%s: error:bad buf1", __func__);
    return ret;
  }

  else if (buf2->in && buf2->in_size) {
    //see the action below
  }

  else if (mctx->size && (mctx->size + buf1->in_size > mctx->commit_size)) {
    log_inf("%s: commit( %#x + %#x > MERGE_MAX(%#x) )", __func__, mctx->size, buf1->in_size, mctx->commit_size);

    ret = save_indexed_data_commit(p_ctx, sctx);
    if (ret < 0)
      return ret;
  }

  else if (mctx->cnt && (mctx->bufs[mctx->cnt - 1].addr + mctx->bufs[mctx->cnt - 1].size != buf1->in)) {
    log_inf("%s: commit(addr gap: last:%llx now:%llx)", __func__,
      mctx->bufs[mctx->cnt - 1].addr + mctx->bufs[mctx->cnt - 1].size, buf1->in);

    ret = save_indexed_data_commit(p_ctx, sctx);
    if (ret < 0)
      return ret;
  }

  else if (mctx->cnt &&
      (mctx->out.addr != buf1->out
        || mctx->out.size != buf1->out_size
        || mctx->out.type != buf1->out_type)) {
    log_inf("%s: commit(out buffer changed %#x@%#llx&%#x->%#x@%#llx&%#x)",
      __func__,
      mctx->out.size, mctx->out.addr, mctx->out.type,
      buf1->out_size, buf1->out, buf1->out_type);

    ret = save_indexed_data_commit(p_ctx, sctx);
    if (ret < 0)
      return ret;
  }


  mctx->out.addr = buf1->out;
  mctx->out.size = buf1->out_size;
  mctx->out.type = buf1->out_type;

  /*add to buf list*/
  dvr_mem_t *pb = &mctx->bufs[mctx->cnt++];
  pb->addr = buf1->in;
  pb->size = buf1->in_size;
  pb->type = buf1->in_type;

  mctx->size += buf1->in_size;

  dvr_indexer_pusi_t *pu = &mctx->pusi[mctx->pusi_cnt++];
  *pu = *pusi;

  if (buf2 && buf2->in) {
    /*the pusi should commit with the buf2, not buf1*/

    log_inf("%s: commit(buffer loop)", __func__);

    mctx->flag |= INDEXER_MERGE_FLAG_1ST_PART;
    ret = save_indexed_data_commit(p_ctx, sctx);
    if (ret < 0)
      return ret;

    pb = &mctx->bufs[mctx->cnt++];
    pb->addr = buf2->in;
    pb->size = buf2->in_size;
    pb->type = buf2->in_type;

    mctx->size += buf2->in_size;

    dvr_indexer_pusi_t *pu = &mctx->pusi[mctx->pusi_cnt++];
    *pu = *pusi;
    mctx->flag |= INDEXER_MERGE_FLAG_2ND_PART;
  }

  return ret;
}

/*
  iterate data blocks with pusi, write data from rb(may need re-encrypt) to seg file.
  io: use the internal buf saved in [out] for encryption.
*/
static int dvr_indexer_record_save_indexed_data(DVR_RecordContext_t *p_ctx, dvr_io_t *io, dvr_indexer_stat_context_t *sctx)
{
  int total = 0;
  dvr_indexer_pusi_t *pusi;
  dvr_io_t buf;
  int ret = 0;


  memset(&buf, 0, sizeof(buf));

  buf.in_type = buf.out_type = dvr_indexer_sec_mode(p_ctx->indexer)? 1 : 0;

  dvr_io_t buf2 = buf;

  while ((pusi = dvr_indexer_get_pusi(p_ctx, &buf, &buf2))) {

    //check to exit, may cost too much time to finish the loop
    if (!recorder_running_nolost(p_ctx))
      break;

    //As the CAS(vmx blk) may care about the addr alignment, do NOT drop any data.
    //process the head data that not covered by pusi
    if (!p_ctx->indexer->data_recorded
        && pusi->start) {

      p_ctx->indexer->data_recorded = 1;

      dvr_io_t buf_tmp;

      buf_tmp.in = (size_t)p_ctx->indexer->rb.buffer;
      buf_tmp.in_size = pusi->start;
      buf_tmp.out = io->out;
      buf_tmp.out_size = io->out_size;

      buf_tmp.in_type = buf_tmp.out_type = buf.out_type;

      ret = save_indexed_data(p_ctx, &buf_tmp, NULL, NULL, 0, sctx);

      if (ret < 0) {
        log_err("record_save: error: fail to save head data.");
        break;
      }
      total += ret;
    }

    //process the pusi data
    if (buf2.out_size) {
      if (p_ctx->flags & DVR_RECORD_FLAG_BLOCKENC) {
        log_err("record_save: error: indexer not in block mode");
        break;
      }
    }

    buf.in = buf.out;
    buf.in_size = buf.out_size;
    buf.out = io->out;
    buf.out_size = io->out_size;

    buf2.in = buf2.out;
    buf2.in_size = buf2.out_size;
    buf2.out = io->out;
    buf2.out_size = io->out_size;

    buf.in_type = buf.out_type = dvr_indexer_sec_mode(p_ctx->indexer)? 1 : 0;

    buf2.in_type = buf.in_type;
    buf2.out_type = buf.out_type;

    ret = save_indexed_data_merge(p_ctx, &buf, &buf2, pusi, sctx);
    if (ret < 0) {
      log_err("record_save: error: fail to save indexed data.");
      break;
    }

    total += ret;

    memset(pusi, 0, sizeof(dvr_indexer_pusi_t));
  }

  /*force commit*/
  ret = save_indexed_data_merge(p_ctx, NULL, NULL, NULL, sctx);

  if (ret < 0) {
    log_err("record_save: error: fail to commit indexed data.");
  } else {
    total += ret;
  }

  return total;
}

/*
  io  : in:data to save, out:internal buf for encryption
  stat: stat context
*/
int dvr_indexer_record_save_data(DVR_RecordContext_t *p_ctx, dvr_io_t *io, dvr_indexer_stat_context_t *sctx)
{
  int len = 0;
  int len2 = 0;
  dvr_io_t buf;

  memset(&buf, 0, sizeof(buf));

  SEG_CALL_INIT(&p_ctx->segment_ops);

  if (!p_ctx->cas_mode) {
    /*fta*/

    /*save indexed non-sec data*/
    len = dvr_indexer_record_save_indexed_data(p_ctx, io, sctx);

  } else if (dvr_indexer_sec_mode(p_ctx->indexer)) {
    /*cas+sec, sec-indexer*/

    /*step1: save non-indexed non-sec data*/
    if (io->in_size) {
      if (!(p_ctx->flags & DVR_RECORD_FLAG_BLOCKENC)) {
        SEG_CALL_RET(write, (p_ctx->segment_handle, (void *)io->in, io->in_size), len2);
        log_inf("W: l(%x)", len2);
      } else {
        log_err("CAS+SEP do not support block mode, [%zx] FTA data lost", io->in_size);
      }
    }

    /*step2: save indexed sec data*/
    len = dvr_indexer_record_save_indexed_data(p_ctx, io, sctx);

  } else if (p_ctx->cas_mode == 2 && !(p_ctx->flags & DVR_RECORD_FLAG_BLOCKENC)) {
    /*cas+sec, non-sec-indexer?*/

    /*step1: save non-indexed sec data*/
    buf.in = io->in;
    buf.in_size = io->in_size;
    buf.in_type = io->in_type;

    buf.out = io->out;
    buf.out_size = io->out_size;
    buf.out_type = io->out_type;

    len2 = dvr_indexer_record_encrypt_data(p_ctx, &buf);
    if (len2 > 0) {
      SEG_CALL_RET(write, (p_ctx->segment_handle, (void *)buf.out, buf.out_size), len2);
      log_inf("W: l(%x)", len2);
    }

    /*step2: save indexed non-sec data*/
    len = dvr_indexer_record_save_indexed_data(p_ctx, io, sctx);

  } else {
    //error

    log_err("CAS+SEP do not support block mode");
  }

  if (len <= 0 && len2 <= 0) {
    log_err("indexer_save: no data saved");
  }

  return len;
}

int dvr_indexer_record_save_data_blocked(DVR_RecordContext_t *p_ctx, dvr_io_t *io, dvr_indexer_stat_context_t *sctx, dvr_indexer_rec_blk_t *bctx)
{
  int len = 0;

  if (!p_ctx->cas_mode) {
    /*fta*/

    /*save indexed non-sec data*/
    len = dvr_indexer_record_save_indexed_data_blocked(p_ctx, io, sctx, bctx);

  } else if (dvr_indexer_sec_mode(p_ctx->indexer)) {
    /*cas+sec, sec-indexer*/

    /*step1: save non-indexed non-sec data*/
    if (io->in_size) {
      if (p_ctx->flags & DVR_RECORD_FLAG_BLOCKENC) {
        log_err("CAS+SEP do not support block mode, [%zx] FTA data lost", io->in_size);
      }
    }

    /*step2: save indexed sec data*/
    len = dvr_indexer_record_save_indexed_data_blocked(p_ctx, io, sctx, bctx);
  } else {

    log_err("FATAL, unsupported cas scenario");
  }

  return len;
}

/*return the pid/fmt if found, or -1*/
int dvr_indexer_record_find_pid(DVR_RecordContext_t *p_ctx, DVR_RecordSegmentStartParams_t *segment, int *format, int *scrambled)
{
  (void)(p_ctx);

  int pid = -1, fmt = -1, sc = -1, index_type = -1;
  int i;

  //find the 1st video track, or audio track if no video.
  for (i = 0; (i < segment->nb_pids) && (index_type != DVR_STREAM_TYPE_VIDEO); i++) {
    #define _TYPE(_t) ((_t) >> 24 & 0xFF)
    #define _FMT(_t)  ((_t) & 0xFF)
    #define _SC(_t)   ((_t) >> 23 & 0x1)

    int type = _TYPE(segment->pids[i].type);

    int action = segment->pid_action[i];
    #define VALID_ACTION(_a) ((_a) == DVR_RECORD_PID_CREATE || (_a) == DVR_RECORD_PID_KEEP)

    /*priority: video > audio*/
    if (type == DVR_STREAM_TYPE_AUDIO
      && index_type != DVR_STREAM_TYPE_VIDEO
      && index_type != DVR_STREAM_TYPE_AUDIO
      && VALID_ACTION(action)) {

      pid = segment->pids[i].pid;
      fmt = _FMT(segment->pids[i].type);
      sc = _SC(segment->pids[i].type);
      index_type = DVR_STREAM_TYPE_AUDIO;

    } else if (type == DVR_STREAM_TYPE_VIDEO
      && index_type != DVR_STREAM_TYPE_VIDEO
      && VALID_ACTION(action)) {

      pid = segment->pids[i].pid;
      fmt = _FMT(segment->pids[i].type);
      sc = _SC(segment->pids[i].type);
      index_type = DVR_STREAM_TYPE_VIDEO;
    }
  }

  switch (fmt) {
  case DVR_VIDEO_FORMAT_MPEG2:
    fmt = TS_INDEXER_VIDEO_FORMAT_MPEG2;
    break;
  case DVR_VIDEO_FORMAT_H264:
    fmt = TS_INDEXER_VIDEO_FORMAT_H264;
    break;
  case DVR_VIDEO_FORMAT_HEVC:
    fmt = TS_INDEXER_VIDEO_FORMAT_HEVC;
    break;
  default:
    fmt = TS_INDEXER_VIDEO_FORMAT_INVALID;
    break;
  }

  if (fmt != -1) {

    if (format)
      *format = fmt;

    if (scrambled)
      *scrambled = sc;

    return pid;
  }

  return -1;
}

