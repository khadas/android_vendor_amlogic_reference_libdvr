#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include "dvr_types.h"
#include "dvr_record.h"
#include "dvr_crypto.h"
#include "dvb_utils.h"
#include "record_device.h"
#include <sys/time.h>
#include <sys/prctl.h>
#include "am_crypt.h"

#include "dvr_utils.h"
#include "dvr_record_inner.h"
#include "dvr_indexer_record.h"
#include "segment_dataout.h"

#define DEBUG_CRYPT 1

#define CHECK_PTS_MAX_COUNT  (20)

//#define DEBUG_PERFORMANCE
#define MAX_DVR_RECORD_SESSION_COUNT 4
#define RECORD_BLOCK_SIZE (256 * 1024)
#define NEW_DEVICE_RECORD_BLOCK_SIZE (1024 * 188)

/**\brief DVR VOD context*/
typedef struct {
  pthread_mutex_t                 mutex;                                /**< VOD mutex lock*/
  pthread_cond_t                  cond;                                 /**< VOD condition*/
  void                            *buffer;                              /**< VOD buffer*/
  uint32_t                        buf_len;                              /**< VOD buffer len*/
} DVR_VodContext_t;

typedef struct {
  struct list_head head;
  unsigned int cmd;
  void *data;
  size_t size;
} DVR_Control_t;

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

extern ssize_t record_device_read_ext(Record_DeviceHandle_t handle, size_t *buf, size_t *len);

static DVR_RecordContext_t record_ctx[MAX_DVR_RECORD_SESSION_COUNT] = {
  [0 ... (MAX_DVR_RECORD_SESSION_COUNT - 1)] =
  {
    .state = DVR_RECORD_STATE_CLOSED
  }
};


static int record_set_segment_ops(DVR_RecordContext_t *p_ctx, int flags)
{
  Segment_Ops_t *ops = &p_ctx->segment_ops;

  memset(ops, 0, sizeof(Segment_Ops_t));

  if (flags & DVR_RECORD_FLAG_DATAOUT) {
    DVR_INFO("%s segment mode: dataout", __func__);
    #define _SET(_op)\
      ops->segment_##_op = segment_dataout_##_op
    _SET(open);
    _SET(close);
    _SET(ioctl);
    _SET(write);
    _SET(update_pts);
    _SET(update_pts_force);
    _SET(tell_position);
    _SET(tell_total_time);
    _SET(store_info);
    _SET(store_allInfo);
    #undef _SET
  } else {
    #define _SET(_op)\
      ops->segment_##_op = segment_##_op
    _SET(open);
    _SET(close);
    _SET(read);
    _SET(write);
    _SET(update_pts);
    _SET(update_pts_force);
    _SET(update_pts_with_index);
    _SET(seek);
    _SET(tell_position);
    _SET(tell_position_time);
    _SET(tell_current_time);
    _SET(tell_total_time);
    _SET(store_info);
    _SET(store_allInfo);
    _SET(load_info);
    _SET(load_allInfo);
    _SET(delete);
    _SET(ongoing);
    _SET(get_cur_segment_size);
    _SET(get_cur_segment_id);
    #undef _SET
  }
  return DVR_SUCCESS;
}

static int dvr_record_control(DVR_RecordContext_t *p_ctx, int cmd, void *data, size_t size)
{
  DVR_RETURN_IF_FALSE(p_ctx);

  switch (cmd) {
    case DVR_RECORD_CMD_ENC_CHANGE_SCB:
      DVR_RETURN_IF_FALSE(data != NULL);
      p_ctx->enc_scb = *(int*)data;
      p_ctx->enc_scb_valid = 1;
      DVR_INFO("enc_change_scb: %x", p_ctx->enc_scb);
      return dvr_indexer_set(p_ctx->indexer, DVR_INDEXER_CMD_ENC_SCB, data, size);
    break;

    default:
      return DVR_SUCCESS;
  }
  return DVR_SUCCESS;
}

static int run_rec_cmds_range(DVR_RecordContext_t *p_ctx, int range)
{
  int ret = DVR_SUCCESS;

  SEG_CALL_INIT(&p_ctx->segment_ops);

  DVR_Control_t *pc;
  list_for_each_entry(pc, &p_ctx->rec_ctrls, head) {
    if (pc->cmd & range) {
      switch (pc->cmd) {
        case SEGMENT_DATAOUT_CMD_SET_CALLBACK:
          if (SEG_CALL_IS_VALID(ioctl)) {
            // coverity[self_assign]
            SEG_CALL_RET(ioctl, (p_ctx->segment_handle, pc->cmd, pc->data, pc->size), ret);
            DVR_RETURN_IF_FALSE(ret == DVR_SUCCESS);
          }
          break;
        case DVR_RECORD_CMD_ENC_CHANGE_SCB:
          ret = dvr_record_control(p_ctx, DVR_RECORD_CMD_ENC_CHANGE_SCB, pc->data, pc->size);
          DVR_RETURN_IF_FALSE(ret == DVR_SUCCESS);
          break;
        default:
          break;
      }
    }
  }
  return ret;
}

static int record_is_valid_pid(DVR_RecordContext_t *p_ctx, int pid)
{
  int i;

  for (i = 0; i < p_ctx->segment_info.nb_pids; i++) {
    if (pid == p_ctx->segment_info.pids[i].pid)
      return 1;
  }
  return 0;
}

static int record_save_pcr(DVR_RecordContext_t *p_ctx, uint8_t *buf, loff_t pos)
{
  uint8_t *p = buf;
  int len;
  uint8_t afc;
  uint64_t pcr = 0;
  int has_pcr = 0;
  int pid;
  int adp_field_len;

  SEG_CALL_INIT(&p_ctx->segment_ops);

  pid = ((p[1] & 0x1f) << 8) | p[2];
  if (pid == 0x1fff || !record_is_valid_pid(p_ctx, pid))
    return has_pcr;

  //scramble = p[3] >> 6;
  //cc = p[3] & 0x0f;
  afc = (p[3] >> 4) & 0x03;

  p += 4;
  len = 184;

  if (afc & 2) {
    adp_field_len = p[0];
    /* Skip adaptation len */
    p++;
    len--;
    /* Parse pcr field, see 13818 spec table I-2-6,adaptation_field */
    if (p[0] & 0x10 && len >= 6 && adp_field_len >= 6) {
    /* get pcr value,pcr is 33bit value */
    pcr = (((uint64_t)(p[1])) << 25)
        | (((uint64_t)p[2]) << 17)
        | (((uint64_t)(p[3])) << 9)
        | (((uint64_t)p[4]) << 1)
        | ((((uint64_t)p[5]) & 0x80) >> 7);
      has_pcr = 1;
    }

    len -= adp_field_len;

    if (len < 0) {
      DVR_INFO("parser pcr: illegal adaptation field length");
      return 0;
    }
  }

  if (has_pcr && p_ctx->index_type == DVR_INDEX_TYPE_PCR) {
    //save newest pcr
    if (p_ctx->pts == pcr/90 &&
      p_ctx->check_pts_count < CHECK_PTS_MAX_COUNT) {
      p_ctx->check_pts_count ++;
    }
    p_ctx->pts = pcr/90;

    SEG_CALL(update_pts, (p_ctx->segment_handle, pcr/90, pos));
  }
  return has_pcr;
}

static int record_do_pcr_index(DVR_RecordContext_t *p_ctx, uint8_t *buf, int len)
{
  uint8_t *p = buf;
  int left = len;
  loff_t pos;
  int has_pcr = 0;

  SEG_CALL_INIT(&p_ctx->segment_ops);

  SEG_CALL_RET_VALID(tell_position, (p_ctx->segment_handle), pos, -1);

  if (pos == -1)
      return has_pcr;

  if (pos >= len) {
    pos = pos - len;
  }
  while (left >= 188) {
    if (*p == 0x47) {
      has_pcr |= record_save_pcr(p_ctx, p, pos);
      p += 188;
      left -= 188;
      pos += 188;
    } else {
      p++;
      left --;
      pos++;
    }
  }
  return has_pcr;
}

static int get_diff_time(struct timeval start_tv, struct timeval end_tv)
{
  return end_tv.tv_sec * 1000 + end_tv.tv_usec / 1000 - start_tv.tv_sec * 1000 - start_tv.tv_usec / 1000;
}

static int notify_recording_status(DVR_RecordContext_t *p_ctx)
{
  DVR_RecordStatus_t record_status;

  SEG_CALL_INIT(&p_ctx->segment_ops);

  memset(&record_status, 0, sizeof(record_status));
  p_ctx->last_send_size = p_ctx->segment_info.size;
  p_ctx->last_send_time = p_ctx->segment_info.duration;
  record_status.state = p_ctx->state;
  record_status.info.id = p_ctx->segment_info.id;
  if (p_ctx->index_type == DVR_INDEX_TYPE_LOCAL_CLOCK) {
    // coverity[self_assign]
    SEG_CALL_RET(tell_total_time, (p_ctx->segment_handle), record_status.info.duration);
  } else
    record_status.info.duration = p_ctx->segment_info.duration;
  record_status.info.size = p_ctx->segment_info.size;
  record_status.info.nb_packets = p_ctx->segment_info.size/188;
  p_ctx->event_notify_fn(DVR_RECORD_EVENT_STATUS, &record_status, p_ctx->event_userdata);
  DVR_INFO("%s notify record status, state:%d, id:%lld, duration:%ld ms, size:%zu loc[%s]",
      __func__, record_status.state,
      record_status.info.id, record_status.info.duration,
      record_status.info.size, p_ctx->location);
  return 0;
}

void *record_thread(void *arg)
{
  DVR_RecordContext_t *p_ctx = (DVR_RecordContext_t *)arg;
  ssize_t len;
  uint8_t *buf, *buf_out;
  uint32_t block_size = p_ctx->block_size;
  loff_t pos = 0;
  int ret = DVR_SUCCESS;
  struct timespec start_ts, end_ts, start_no_pcr_ts, end_no_pcr_ts;
  DVR_RecordStatus_t record_status;
  int has_pcr;
  int pcr_rec_len = 0;
  DVR_Bool_t guarded_size_exceeded = DVR_FALSE;

  time_t pre_time = 0;
  DVR_SecureBuffer_t secure_buf = {0,0};
  DVR_NewDmxSecureBuffer_t new_dmx_secure_buf;
  int first_read = 0;

  clock_gettime(CLOCK_MONOTONIC, &start_ts);

  if (p_ctx->last_rec_end_valid) {
    int compensation = dvr_prop_read_int("vendor.tv.libdvr.compensation", 1);

    if (compensation) {
      #define _t_diff(_t1, _t2) (((_t1)->tv_sec*1000 + (_t1)->tv_nsec/1000000) -\
              ((_t2)->tv_sec*1000 + (_t2)->tv_nsec/1000000))
      DVR_INFO("%s, %ldms compensated.", __func__, _t_diff(&start_ts, &p_ctx->last_rec_end_ts));

      start_ts = p_ctx->last_rec_end_ts;
    }

    p_ctx->last_rec_end_ts_valid = 0;
    p_ctx->last_rec_end_valid = 0;
  }

  SEG_CALL_INIT(&p_ctx->segment_ops);

  prctl(PR_SET_NAME,"DvrRecording");

  // Force to use LOCAL_CLOCK as index type if force_sysclock is on. Please
  // refer to SWPL-75327
  if (p_ctx->force_sysclock)
    p_ctx->index_type = DVR_INDEX_TYPE_LOCAL_CLOCK;
  else
    p_ctx->index_type = DVR_INDEX_TYPE_INVALID;

  int block_mode = (p_ctx->flags & DVR_RECORD_FLAG_BLOCKENC)? 1 : 0;

  /*buf for non-secure read*/
  size_t buf_size = block_size;

  uint8_t *buf_blk = (uint8_t *)calloc(1, buf_size);
  if (!buf_blk) {
    DVR_INFO("%s, malloc failed", __func__);
    return NULL;
  }

  buf = buf_blk;

  /*buf for encryption output*/
  int buf_out_size = 0;

  if (p_ctx->is_secure_mode)
    buf_out_size = p_ctx->secbuf_size + 188;
  else
    buf_out_size = block_size + 188;

  buf_out = (uint8_t *)malloc(buf_out_size);
  if (!buf_out) {
    DVR_INFO("%s, malloc failed", __func__);
    free(buf_blk);
    return NULL;
  }

  memset(&record_status, 0, sizeof(record_status));
  record_status.state = DVR_RECORD_STATE_STARTED;

  if (p_ctx->event_notify_fn) {
    record_status.info.id = p_ctx->segment_info.id;
    p_ctx->event_notify_fn(DVR_RECORD_EVENT_STATUS, &record_status, p_ctx->event_userdata);
    DVR_INFO("%s line %d notify record status, state:%d id=%lld",
          __func__,__LINE__, record_status.state, p_ctx->segment_info.id);
  }

  DVR_INFO("%s, --secure_mode:%d, block_size:%#x, cryptor:%p, enc_fun:%p,"
            "indexer:%p, buf_size:%#x, buf_out_size:%#x, block_mode:%d",
        __func__,
        p_ctx->is_secure_mode,
        block_size,
        p_ctx->cryptor, p_ctx->enc_func,
        p_ctx->indexer,
        buf_size, buf_out_size,
        block_mode);

  p_ctx->check_pts_count = 0;
  p_ctx->check_no_pts_count++;
  p_ctx->last_send_size = 0;
  p_ctx->last_send_time = 0;
  struct timeval t1, t2, t3, t4, t5, t6, t7;

  dvr_io_t io = {
    .in = (size_t)buf_blk,
    .in_size = block_size,
    .in_type = 0,
  };

  dvr_indexer_stat_context_t sctx = {
    .time_rec_start = &start_ts,
    .time_last_store = &pre_time,
    .time_rec_last_valid = &p_ctx->last_rec_end_ts_valid,
    .time_rec_last = &p_ctx->last_rec_end_ts,
  };

  dvr_indexer_rec_blk_t *bctx = NULL;

  if (p_ctx->indexer && block_mode) {
    if (p_ctx->last_bctx) {

      //restore the last bctx status
      bctx = p_ctx->last_bctx;

      DVR_INFO("indexer: use last bctx(%p)", bctx);

    } else {

      bctx = calloc(1, sizeof(dvr_indexer_rec_blk_t));

      bctx->start = (size_t)buf_blk;
      bctx->size = buf_size;
      bctx->w_ptr = 0;
      bctx->r_ptr = 0;

      bctx->pusi_cnt = 0;
      bctx->blk_size = block_size;

      bctx->last_pusi_cut = -1;

      if (p_ctx->indexer) {
        bctx->start = (size_t)p_ctx->indexer->rb.buffer;
        bctx->size = p_ctx->indexer->rb.len;
      }

      DVR_INFO("indexer: new bctx(%p)", bctx);

      p_ctx->last_bctx = bctx;
    }
  }

  while (p_ctx->state == DVR_RECORD_STATE_STARTED ||
      p_ctx->state == DVR_RECORD_STATE_PAUSE) {

    gettimeofday(&t1, NULL);

    if (p_ctx->indexer) {
      /*indexer procedure*/

      io.in = (size_t)buf_blk,
      io.in_size = block_size,
      io.in_type = 0,

      len = dvr_indexer_record_read_data(p_ctx, &io, 1000);

      if (len > 0) {

        io.in = io.out;
        io.in_size = io.out_size;
        io.in_type = io.out_type;

        if (dvr_indexer_record_parse_data(p_ctx, &io)) {
          DVR_INFO("indexer parse error");
          continue;
        }
      }

    } else {
      /* data from dmx, normal dvr case */
      if (p_ctx->is_secure_mode) {
        if (p_ctx->is_new_dmx) {
          /* We resolve the below invoke for dvbcore to be under safety status */
          memset(&new_dmx_secure_buf, 0, sizeof(new_dmx_secure_buf));
          record_device_read(p_ctx->dev_handle, &new_dmx_secure_buf,
              sizeof(new_dmx_secure_buf), 10);

          /* Read data from secure demux TA */
          len = record_device_read_ext(p_ctx->dev_handle, &secure_buf.addr,
              &secure_buf.len);
        } else {
            memset(&secure_buf, 0, sizeof(secure_buf));
            len = record_device_read(p_ctx->dev_handle, &secure_buf,
                sizeof(secure_buf), 1000);
        }

      } else {/*non-sec data*/
          len = record_device_read(p_ctx->dev_handle, buf, block_size, 1000);
      }
    }

    if (len == DVR_FAILURE) {
      //usleep(10*1000);
      //DVR_INFO("%s, start_read error", __func__);
      continue;
    }

    if (p_ctx->state == DVR_RECORD_STATE_PAUSE) {
      //wait resume record

      //
      //TODO: fix for indexer
      //

      usleep(20*1000);
      continue;
    }

    gettimeofday(&t2, NULL);

    guarded_size_exceeded = DVR_FALSE;
    if ( p_ctx->guarded_segment_size > 0 &&
        p_ctx->segment_info.size+len >= p_ctx->guarded_segment_size) {
      guarded_size_exceeded = DVR_TRUE;
    }
    /* Got data from device, record it */
    ret = 0;
    if (guarded_size_exceeded) {
      len = 0;
      ret = 0;
      DVR_ERROR("Skip segment_write due to current segment size %u exceeding"
        " guarded segment size", p_ctx->segment_info.size);
    } else if (p_ctx->discard_coming_data) {
      len = 0;
      ret = 0;
      DVR_ERROR("Skip segment_write due to total size exceeding max size too much");
    } else {

      if (p_ctx->indexer) {
        /*indexer procedure*/
        io.in = io.out;
        io.in_size = io.out_size;
        io.in_type = io.out_type;

        //no output in save proc,
        //set to provide the internal buff for encryption
        io.out = (size_t)buf_out;
        io.out_size = buf_out_size;
        io.out_type = 0;

        if (block_mode)
          len = dvr_indexer_record_save_data_blocked(p_ctx, &io, &sctx, bctx);
        else
          len = dvr_indexer_record_save_data(p_ctx, &io, &sctx);

        goto store_end;

      } else if (p_ctx->enc_func) {
        /* Encrypt record data */
        DVR_CryptoParams_t crypto_params;

        memset(&crypto_params, 0, sizeof(crypto_params));
        crypto_params.type = DVR_CRYPTO_TYPE_ENCRYPT;
        memcpy(crypto_params.location, p_ctx->location, sizeof(p_ctx->location));
        crypto_params.segment_id = p_ctx->segment_info.id;
        crypto_params.offset = p_ctx->segment_info.size;

        if (p_ctx->is_secure_mode) {
          crypto_params.input_buffer.type = DVR_BUFFER_TYPE_SECURE;
          crypto_params.input_buffer.addr = secure_buf.addr;
          crypto_params.input_buffer.size = secure_buf.len;
          crypto_params.output_buffer.size = p_ctx->secbuf_size + 188;
        } else {
          crypto_params.input_buffer.type = DVR_BUFFER_TYPE_NORMAL;
          crypto_params.input_buffer.addr = (size_t)buf;
          crypto_params.input_buffer.size = len;
          crypto_params.output_buffer.size = block_size + 188;
        }

        crypto_params.output_buffer.type = DVR_BUFFER_TYPE_NORMAL;
        crypto_params.output_buffer.addr = (size_t)buf_out;

        p_ctx->enc_func(&crypto_params, p_ctx->enc_userdata);
        gettimeofday(&t3, NULL);
        /* Out buffer length may not equal in buffer length */
        if (crypto_params.output_size > 0) {
          // coverity[self_assign]
          SEG_CALL_RET(write, (p_ctx->segment_handle, buf_out, crypto_params.output_size), ret);
          len = crypto_params.output_size;
        } else {
          len = 0;
        }

      } else if (p_ctx->cryptor) {
        /* Encrypt with clear key */
        int crypt_len = len;
        am_crypt_demo_crypt(p_ctx->cryptor, buf_out, buf, &crypt_len, 0);
        len = crypt_len;
        gettimeofday(&t3, NULL);
        // coverity[self_assign]
        SEG_CALL_RET(write, (p_ctx->segment_handle, buf_out, len), ret);

      } else {
        if (first_read == 0) {
          first_read = 1;
          DVR_INFO("%s：%d,first read ts", __func__,__LINE__);
        }

        gettimeofday(&t3, NULL);

        // coverity[self_assign]
        SEG_CALL_RET(write, (p_ctx->segment_handle, buf, len), ret);
      }
    }

    gettimeofday(&t4, NULL);

    //add DVR_RECORD_EVENT_WRITE_ERROR event if write error
    if (ret == -1 && len > 0 && p_ctx->event_notify_fn) {
      //send write event
       if (p_ctx->event_notify_fn) {
         memset(&record_status, 0, sizeof(record_status));
         DVR_INFO("%s:%d,send event write error", __func__,__LINE__);
         record_status.info.id = p_ctx->segment_info.id;
         p_ctx->event_notify_fn(DVR_RECORD_EVENT_WRITE_ERROR, &record_status, p_ctx->event_userdata);
        }
        DVR_INFO("%s,write error %d", __func__,__LINE__);
      goto end;
    }

    if (len > 0 && SEG_CALL_IS_VALID(tell_position)) {
      /* Do time index */
      uint8_t *index_buf = (p_ctx->enc_func || p_ctx->cryptor)? buf_out : buf;
      // coverity[self_assign]
      SEG_CALL_RET(tell_position, (p_ctx->segment_handle), pos);
      has_pcr = record_do_pcr_index(p_ctx, index_buf, len);
      if (has_pcr == 0 && p_ctx->index_type == DVR_INDEX_TYPE_INVALID) {
        clock_gettime(CLOCK_MONOTONIC, &end_ts);
        if ((end_ts.tv_sec*1000 + end_ts.tv_nsec/1000000) -
            (start_ts.tv_sec*1000 + start_ts.tv_nsec/1000000) > 40) {
          /* PCR interval threshold > 40 ms*/
          DVR_INFO("%s use local clock time index", __func__);
          p_ctx->index_type = DVR_INDEX_TYPE_LOCAL_CLOCK;
        }
      } else if (has_pcr && p_ctx->index_type == DVR_INDEX_TYPE_INVALID){
        DVR_INFO("%s use pcr time index", __func__);
        p_ctx->index_type = DVR_INDEX_TYPE_PCR;
        record_do_pcr_index(p_ctx, index_buf, len);
      }
      gettimeofday(&t5, NULL);
      if (p_ctx->index_type == DVR_INDEX_TYPE_PCR) {
        if (has_pcr == 0) {
          if (p_ctx->check_no_pts_count < 2 * CHECK_PTS_MAX_COUNT) {
            if (p_ctx->check_no_pts_count == 0) {
              clock_gettime(CLOCK_MONOTONIC, &start_no_pcr_ts);
              clock_gettime(CLOCK_MONOTONIC, &start_ts);
            }
            p_ctx->check_no_pts_count++;
          }
        } else {
          clock_gettime(CLOCK_MONOTONIC, &start_no_pcr_ts);
          p_ctx->check_no_pts_count = 0;
        }
      }
      /* Update segment i nfo */
      p_ctx->segment_info.size += len;

      /*Duration need use pcr to calculate, todo...*/
      if (p_ctx->index_type == DVR_INDEX_TYPE_PCR) {
        // coverity[self_assign]
        SEG_CALL_RET(tell_total_time, (p_ctx->segment_handle), p_ctx->segment_info.duration);
        if (pre_time == 0)
          pre_time = p_ctx->segment_info.duration;
      } else if (p_ctx->index_type == DVR_INDEX_TYPE_LOCAL_CLOCK) {
        clock_gettime(CLOCK_MONOTONIC, &end_ts);
        p_ctx->segment_info.duration = (end_ts.tv_sec*1000 + end_ts.tv_nsec/1000000) -
          (start_ts.tv_sec*1000 + start_ts.tv_nsec/1000000) + pcr_rec_len;
        p_ctx->last_rec_end_ts = end_ts;
        p_ctx->last_rec_end_ts_valid = 1;
        if (pre_time == 0)
          pre_time = p_ctx->segment_info.duration;
        SEG_CALL(update_pts, (p_ctx->segment_handle, p_ctx->segment_info.duration, pos));
      } else {
        DVR_INFO("%s can NOT do time index", __func__);
      }

      if (p_ctx->index_type == DVR_INDEX_TYPE_PCR &&
          p_ctx->check_pts_count == CHECK_PTS_MAX_COUNT) {
        DVR_INFO("%s change time from pcr to local time", __func__);
        if (pcr_rec_len == 0) {
          // coverity[self_assign]
          SEG_CALL_RET(tell_total_time, (p_ctx->segment_handle), pcr_rec_len);
        }
        p_ctx->index_type = DVR_INDEX_TYPE_LOCAL_CLOCK;
        if (pcr_rec_len == 0) {
          // coverity[self_assign]
          SEG_CALL_RET(tell_total_time, (p_ctx->segment_handle), pcr_rec_len);
        }
        clock_gettime(CLOCK_MONOTONIC, &start_ts);
      }

      if (p_ctx->index_type == DVR_INDEX_TYPE_PCR ) {
         clock_gettime(CLOCK_MONOTONIC, &end_no_pcr_ts);
         int diff = (int)(end_no_pcr_ts.tv_sec*1000 + end_no_pcr_ts.tv_nsec/1000000) -
          (int)(start_no_pcr_ts.tv_sec*1000 + start_no_pcr_ts.tv_nsec/1000000);
         if (diff > 3000) {
            DVR_INFO("%s no pcr change time from pcr to local time diff[%d]", __func__, diff);
            if (pcr_rec_len == 0) {
              // coverity[self_assign]
              SEG_CALL_RET(tell_total_time, (p_ctx->segment_handle), pcr_rec_len);
            }
            p_ctx->index_type = DVR_INDEX_TYPE_LOCAL_CLOCK;
         }
      }
      p_ctx->segment_info.nb_packets = p_ctx->segment_info.size/188;

      if (p_ctx->segment_info.duration - pre_time > DVR_STORE_INFO_TIME) {
        pre_time = p_ctx->segment_info.duration + DVR_STORE_INFO_TIME;
        time_t duration = p_ctx->segment_info.duration;
        if (p_ctx->index_type == DVR_INDEX_TYPE_LOCAL_CLOCK) {
          // coverity[self_assign]
          SEG_CALL_RET(tell_total_time, (p_ctx->segment_handle), p_ctx->segment_info.duration);
        }
        SEG_CALL(store_info, (p_ctx->segment_handle, &p_ctx->segment_info));
        p_ctx->segment_info.duration = duration;
      }
    } else {
      gettimeofday(&t5, NULL);
    }

store_end:
    gettimeofday(&t6, NULL);
     /*Event notification*/
    DVR_Bool_t condA1 = (p_ctx->notification_size > 0);
    DVR_Bool_t condA2 = ((p_ctx->segment_info.size-p_ctx->last_send_size) >= p_ctx->notification_size);
    DVR_Bool_t condA3 = (p_ctx->notification_time > 0);
    DVR_Bool_t condA4 = ((p_ctx->segment_info.duration-p_ctx->last_send_time) >= p_ctx->notification_time);
    DVR_Bool_t condA5 = (guarded_size_exceeded);
    DVR_Bool_t condA6 = (p_ctx->discard_coming_data);
    DVR_Bool_t condB = (p_ctx->event_notify_fn != NULL);
    DVR_Bool_t condC = (p_ctx->segment_info.duration > 0);
    DVR_Bool_t condD = (p_ctx->state == DVR_RECORD_STATE_STARTED);
    if (((condA1 && condA2) || (condA3 && condA4) || condA5 || condA6)
      && condB && condC && condD) {
      notify_recording_status(p_ctx);
    }
    gettimeofday(&t7, NULL);
#ifdef DEBUG_PERFORMANCE
    DVR_INFO("record count, read:%dms, encrypt:%dms, write:%dms, index:%dms, store:%dms, notify:%dms total:%dms read len:%zd notify [%d]diff[%d]",
        get_diff_time(t1, t2), get_diff_time(t2, t3), get_diff_time(t3, t4), get_diff_time(t4, t5),
        get_diff_time(t5, t6), get_diff_time(t6, t7), get_diff_time(t1, t5), len,
        p_ctx->notification_time,p_ctx->segment_info.duration -p_ctx->last_send_time);
#endif
    if (len == 0) {
      usleep(20*1000);
    }
  }

  notify_recording_status(p_ctx);

end:
  free((void *)buf_blk);
  free((void *)buf_out);

  if (p_ctx->indexer)
    dvr_indexer_record_cleanup(p_ctx);

  DVR_INFO("exit %s", __func__);

  return NULL;
}

int dvr_record_open(DVR_RecordHandle_t *p_handle, DVR_RecordOpenParams_t *params)
{
  DVR_RecordContext_t *p_ctx;
  Record_DeviceOpenParams_t dev_open_params;
  int ret = DVR_SUCCESS;
  uint32_t i;

  DVR_RETURN_IF_FALSE(p_handle);
  DVR_RETURN_IF_FALSE(params);

  for (i = 0; i < MAX_DVR_RECORD_SESSION_COUNT; i++) {
    if (record_ctx[i].state == DVR_RECORD_STATE_CLOSED) {
      break;
    }
  }
  DVR_RETURN_IF_FALSE(i < MAX_DVR_RECORD_SESSION_COUNT);
  DVR_RETURN_IF_FALSE(record_ctx[i].state == DVR_RECORD_STATE_CLOSED);

  p_ctx = &record_ctx[i];
  memset(p_ctx, 0, sizeof(DVR_RecordContext_t));
  p_ctx->state = DVR_RECORD_STATE_CLOSED;

  DVR_INFO("%s , current state:%d, dmx_id:%d, notification_size:%zu, flags:%#x, keylen:%d ",
        __func__, p_ctx->state, params->dmx_dev_id,
    params->notification_size,
    params->flags, params->keylen);

  /*Process event params*/
  p_ctx->notification_size = params->notification_size;
  p_ctx->notification_time = params->notification_time;

  p_ctx->event_notify_fn = params->event_fn;
  p_ctx->event_userdata = params->event_userdata;
  p_ctx->last_send_size = 0;
  p_ctx->last_send_time = 0;
  p_ctx->pts = ULLONG_MAX;

  p_ctx->tse_dmx_dev_id = params->tse_dmx_dev_id;

#if DEBUG_CRYPT
  int force_crypt = dvr_prop_read_int("vendor.tv.libdvr.force_crypt", -1);
  if (force_crypt == 1) {
    p_ctx->cryptor = am_crypt_demo_open(NULL, NULL, 1);
    if (!p_ctx->cryptor) {
      DVR_INFO("%s, open demo cryptor failed!!!\n", __func__);
    } else {
      DVR_INFO("%s, demo cryptor opened [force].\n", __func__);
    }

    int tse_dev = dvr_prop_read_int("vendor.tv.libdvr.tse_dev", -1);
    p_ctx->tse_dmx_dev_id = (tse_dev != -1)? tse_dev : 7;

  } else
#endif
  if (params->keylen > 0) {
    p_ctx->cryptor = am_crypt_demo_open(params->clearkey,
                params->cleariv,
                params->keylen * 8);
    if (!p_ctx->cryptor) {
      DVR_INFO("%s , open demo cryptor failed!!!\n", __func__);
    } else {
      DVR_INFO("%s , open demo cryptor successfully.\n", __func__);
    }

    int tse_dev = dvr_prop_read_int("vendor.tv.libdvr.tse_dev", -1);
    if (tse_dev != -1)
      p_ctx->tse_dmx_dev_id = tse_dev;

  } else {
    p_ctx->cryptor = NULL;
  }

  //check is new driver
  p_ctx->is_new_dmx = dvr_check_dmx_isNew();
  /*Process crypto params, todo*/
  memset((void *)&dev_open_params, 0, sizeof(dev_open_params));
  if (params->data_from_memory) {
    /* data from memory, VOD case */
    p_ctx->is_vod = 1;
  } else {
    p_ctx->is_vod = 0;
    /* data from dmx, normal dvr case */
    dev_open_params.dmx_dev_id = params->dmx_dev_id;
    //set dvr flush size
    dev_open_params.buf_size = (params->flush_size > 0 ? params->flush_size : RECORD_BLOCK_SIZE);
    //set dvbcore ringbuf size
    dev_open_params.ringbuf_size = params->ringbuf_size;

    dev_open_params.indexer_mode = (params->flags & DVR_RECORD_FLAG_INDEXED)? 1 : 0;

    dev_open_params.ext_mode = (params->flags & DVR_RECORD_FLAG_EXT_TSEENC)? REC_DEV_EXT_TSE : 0;

    ret = record_device_open(&p_ctx->dev_handle, &dev_open_params);
    if (ret != DVR_SUCCESS) {
      DVR_INFO("%s, open record devices failed", __func__);
      return DVR_FAILURE;
    }
  }

  p_ctx->dmx_dev_id = params->dmx_dev_id;

  p_ctx->block_size = (params->flush_size > 0 ? params->flush_size : RECORD_BLOCK_SIZE);

  p_ctx->enc_func = NULL;
  p_ctx->enc_userdata = NULL;
  p_ctx->is_secure_mode = 0;
  p_ctx->state = DVR_RECORD_STATE_OPENED;
  p_ctx->force_sysclock = params->force_sysclock;
  p_ctx->guarded_segment_size = params->guarded_segment_size;
  if (p_ctx->guarded_segment_size <= 0) {
    DVR_WARN("Odd guarded_segment_size value %lld is given. Change it to"
        " 0 to disable segment guarding mechanism.", p_ctx->guarded_segment_size);
    p_ctx->guarded_segment_size = 0;
  }
  p_ctx->discard_coming_data = DVR_FALSE;
  DVR_INFO("%s, block_size:%#x is_new:%d", __func__, p_ctx->block_size, p_ctx->is_new_dmx);

  record_set_segment_ops(p_ctx, params->flags);
  INIT_LIST_HEAD(&p_ctx->rec_ctrls);


  p_ctx->flags = params->flags;
  p_ctx->dmx2_dev_id = params->fta_dmx_dev_id;

  /*
    EXT_TSE mode, prepare secmem and encryption pipe.
    Contact CAS for more info.
  */
  if (p_ctx->flags & DVR_RECORD_FLAG_EXT_TSEENC) {

    int secure = (p_ctx->flags & DVR_RECORD_FLAG_SCRAMBLED)? 1 : 0;

    if (secure) {
      uint8_t *p_sec_buf = NULL;
      uint32_t sec_buf_len = 188 * 1024 * 20;

      int ret = record_device_set_secure_buffer(p_ctx->dev_handle, &p_sec_buf, sec_buf_len);
      DVR_INFO("%s: [EXT TSE] set secmem[size:%#x], ret:%d", __func__, sec_buf_len, ret);

      p_ctx->is_secure_mode = 1;
      p_ctx->secbuf_size = sec_buf_len;
      p_ctx->secbuf = (size_t)p_sec_buf;
    }

    p_ctx->tse_crypt.dmx_dev_id = params->tse_dmx_dev_id;
    p_ctx->tse_crypt.flush_size = p_ctx->block_size;
    p_ctx->tse_crypt.ringbuf_size = params->ringbuf_size;
    p_ctx->tse_crypt.secure = secure;
    p_ctx->tse_crypt.crypt_mode = TSX_CRYPT_ENC_DATA_ONLY;
    ret = dvr_tsx_crypt_open(&p_ctx->tse_crypt);
    DVR_INFO("%s: [EXT TSE] tsx crypt open, dmx:%d, sec:%d, ret:%d",
      __func__, p_ctx->tse_crypt.dmx_dev_id, secure, ret);
  }

  if (params->flags & DVR_RECORD_FLAG_INDEXED) {
    p_ctx->mctx = calloc(1, sizeof(dvr_indexer_merge_context_t));
    DVR_INFO("indexer: new mctx(%p)", p_ctx->mctx);

    p_ctx->mctx->commit_size = dvr_prop_read_int("vendor.tv.libdvr.commit_size", 188 * 1024);
    DVR_INFO("indexer: commit_size: %#x", p_ctx->mctx->commit_size);
  }

  *p_handle = p_ctx;
  return DVR_SUCCESS;
}

int dvr_record_close(DVR_RecordHandle_t handle)
{
  DVR_RecordContext_t *p_ctx;
  int ret = DVR_SUCCESS;
  uint32_t i;

  p_ctx = (DVR_RecordContext_t *)handle;
  for (i = 0; i < MAX_DVR_RECORD_SESSION_COUNT; i++) {
    if (p_ctx == &record_ctx[i])
      break;
  }
  DVR_RETURN_IF_FALSE(p_ctx == &record_ctx[i]);

  DVR_INFO("%s , current state:%d", __func__, p_ctx->state);
  DVR_RETURN_IF_FALSE(p_ctx->state != DVR_RECORD_STATE_CLOSED);
  if (p_ctx->cryptor) {
    am_crypt_demo_close(p_ctx->cryptor);
    p_ctx->cryptor = NULL;
  }
  if (p_ctx->is_vod) {
    ret = DVR_SUCCESS;
  } else {
    ret = record_device_close(p_ctx->dev_handle);
    if (ret != DVR_SUCCESS) {
      DVR_INFO("%s, failed", __func__);
    }

    if (record_device_is_valid_handle(p_ctx->dev_handle2)) {
      ret = record_device_close(p_ctx->dev_handle2);
      if (ret != DVR_SUCCESS) {
        DVR_INFO("%s, 2 failed", __func__);
      }
    }

    ret = dvr_tsx_crypt_close(&p_ctx->tse_crypt);
  }

  if (!list_empty(&p_ctx->rec_ctrls)) {
    DVR_Control_t *pc, *pc_tmp;
    list_for_each_entry_safe(pc, pc_tmp, &p_ctx->rec_ctrls, head) {
      list_del(&pc->head);
      if (pc->data)
        free(pc->data);
      free(pc);
    }
  }

  memset(p_ctx, 0, sizeof(DVR_RecordContext_t));
  p_ctx->state = DVR_RECORD_STATE_CLOSED;
  return ret;
}

int dvr_record_pause(DVR_RecordHandle_t handle)
{
  DVR_RecordContext_t *p_ctx;
  int ret = DVR_SUCCESS;
  uint32_t i;

  p_ctx = (DVR_RecordContext_t *)handle;
  for (i = 0; i < MAX_DVR_RECORD_SESSION_COUNT; i++) {
    if (p_ctx == &record_ctx[i])
      break;
  }
  DVR_RETURN_IF_FALSE(p_ctx == &record_ctx[i]);

  DVR_INFO("%s , current state:%d", __func__, p_ctx->state);
  DVR_RETURN_IF_FALSE(p_ctx->state != DVR_RECORD_STATE_CLOSED);

  if (p_ctx->is_vod) {
    ret = DVR_SUCCESS;
  }
  //set pause state,will not store ts into segment
  p_ctx->state = DVR_RECORD_STATE_PAUSE;
  return ret;
}

int dvr_record_resume(DVR_RecordHandle_t handle)
{
  DVR_RecordContext_t *p_ctx;
  int ret = DVR_SUCCESS;
  uint32_t i;

  p_ctx = (DVR_RecordContext_t *)handle;
  for (i = 0; i < MAX_DVR_RECORD_SESSION_COUNT; i++) {
    if (p_ctx == &record_ctx[i])
      break;
  }
  DVR_RETURN_IF_FALSE(p_ctx == &record_ctx[i]);

  DVR_INFO("%s , current state:%d", __func__, p_ctx->state);
  DVR_RETURN_IF_FALSE(p_ctx->state != DVR_RECORD_STATE_CLOSED);

  if (p_ctx->is_vod) {
    ret = DVR_SUCCESS;
  }
  //set stated state,will resume store ts into segment
  p_ctx->state = DVR_RECORD_STATE_STARTED;
  return ret;
}

#if 0
int dvr_record_register_encryption(DVR_RecordHandle_t handle,
    DVR_CryptoFunction_t cb,
    DVR_CryptoParams_t params,
    void *userdata)
{
  return DVR_SUCCESS;
}
#endif

static int start_indexer(DVR_RecordContext_t *p_ctx, int pid, int fmt, int sc, int idr_only)
{
  int secure_mode = (p_ctx->cas_mode == 2)? (sc? 1 : 0) : p_ctx->cas_mode;
  size_t size = secure_mode? p_ctx->secbuf_size : p_ctx->block_size * 10;
  size_t buf = secure_mode? p_ctx->secbuf : (size_t)malloc(size);

  /*buf size must be a multiple of block_size, in block mode*/
  if ((p_ctx->flags & DVR_RECORD_FLAG_BLOCKENC)
      && (size % p_ctx->block_size)) {
    DVR_ERROR("open indexer: error: [blk] buf size:%#x, blk size:%#x",
        size, p_ctx->block_size);
    return DVR_FAILURE;
  }

  size_t indexer_session = 0;

  if (secure_mode)
    indexer_session = record_device_get_secure_private(p_ctx->dev_handle);

  p_ctx->indexer = dvr_indexer_open(secure_mode, buf, size, indexer_session);

  DVR_INFO("open indexer[%s] for pid:%#x fmt:%#x sc:%d idr_only:%d, rb[%#zx@%#zx] sess[%zx], [%s]",
      (secure_mode)? "sec" : "non-sec",
      pid, fmt, sc, idr_only,
      size, buf,
      indexer_session,
      p_ctx->indexer? "ok" : "fail");

  if (size % 188) {
      DVR_ERROR("ERROR: rb size is not 188 aligned.");
  }

  if (p_ctx->indexer) {
    dvr_indexer_video_param_t vp = {
      .pid = pid,
      .format = fmt,
      .only_report_idr_iframe = idr_only,
    };
    dvr_indexer_set_video(p_ctx->indexer, &vp);
    p_ctx->indexer_pid = pid;
    p_ctx->indexer_fmt = fmt;
  }

  return p_ctx->indexer? DVR_SUCCESS : DVR_FAILURE;
}

int dvr_record_start_segment(DVR_RecordHandle_t handle, DVR_RecordStartParams_t *params)
{
  DVR_RecordContext_t *p_ctx;
  Segment_OpenParams_t open_params;
  int ret = DVR_SUCCESS;
  uint32_t i;

  p_ctx = (DVR_RecordContext_t *)handle;
  for (i = 0; i < MAX_DVR_RECORD_SESSION_COUNT; i++) {
    if (p_ctx == &record_ctx[i])
      break;
  }
  DVR_RETURN_IF_FALSE(p_ctx == &record_ctx[i]);

  SEG_CALL_INIT(&p_ctx->segment_ops);

  DVR_INFO("%s , current state:%d pids:%d params->location:%s", __func__, p_ctx->state, params->segment.nb_pids, params->location);
  DVR_RETURN_IF_FALSE(p_ctx->state != DVR_RECORD_STATE_STARTED);
  DVR_RETURN_IF_FALSE(p_ctx->state != DVR_RECORD_STATE_CLOSED);
  DVR_RETURN_IF_FALSE(params);
  DVR_RETURN_IF_FALSE(strlen((const char *)params->location) < DVR_MAX_LOCATION_SIZE);

  if (SEG_CALL_IS_VALID(open)) {
    memset(&open_params, 0, sizeof(open_params));

    memcpy(open_params.location, params->location, sizeof(params->location));
    open_params.segment_id = params->segment.segment_id;
    open_params.mode = SEGMENT_MODE_WRITE;
    open_params.force_sysclock = p_ctx->force_sysclock;

    // coverity[self_assign]
    SEG_CALL_RET(open, (&open_params, &p_ctx->segment_handle), ret);
    DVR_RETURN_IF_FALSE(ret == DVR_SUCCESS);

    run_rec_cmds_range(p_ctx, SEGMENT_DATAOUT_CMD_SET_CALLBACK);
  }

  /*process params*/
  {
    memcpy(p_ctx->location, params->location, sizeof(params->location));
    //need all params??
    memcpy(&p_ctx->segment_params, &params->segment, sizeof(params->segment));
    /*save current segment info*/
    memset(&p_ctx->segment_info, 0, sizeof(p_ctx->segment_info));
    p_ctx->segment_info.id = params->segment.segment_id;
    p_ctx->segment_info.nb_pids = params->segment.nb_pids;
    memcpy(p_ctx->segment_info.pids, params->segment.pids, params->segment.nb_pids*sizeof(DVR_StreamPid_t));
  }


  #define _TYPE(_t) ((_t) >> 24 & 0xFF)
  #define _FMT(_t)  ((_t) & 0xFF)
  #define _SC(_t)   ((_t) >> 23 & 0x1)

  if (!p_ctx->is_vod) {
    /* normal dvr case */

    if (p_ctx->flags & DVR_RECORD_FLAG_INDEXED) {
      //pay attention to the check here.
      p_ctx->cas_mode = p_ctx->is_secure_mode? 1 : 0;

      int auto_sc = dvr_prop_read_int("vendor.tv.libdvr.auto_sc", 0);

      /*check if _SC flag valid*/
      if (p_ctx->cas_mode) {
        int sc_cnt = 0;

        for (i = 0; i < params->segment.nb_pids; i++) {

          /*auto set scrambled to video and audio*/
          if (auto_sc) {
            if (_TYPE(params->segment.pids[i].type) == DVR_STREAM_TYPE_VIDEO
                || _TYPE(params->segment.pids[i].type) == DVR_STREAM_TYPE_AUDIO)
              params->segment.pids[i].type |= (1 << 23);
          }

          sc_cnt += _SC(params->segment.pids[i].type);
        }

        if (sc_cnt && sc_cnt != params->segment.nb_pids)
          p_ctx->cas_mode = 2;
      }

      DVR_INFO("cas_mode:%d, indexer_mode:%d, secure_mode:%d",
          p_ctx->cas_mode,
          (p_ctx->flags & DVR_RECORD_FLAG_INDEXED)? 1 : 0,
          p_ctx->is_secure_mode);

      if (p_ctx->cas_mode == 2
          && p_ctx->flags & DVR_RECORD_FLAG_BLOCKENC) {
        DVR_ERROR("CAS+SEP do not support block mode");
        return DVR_FAILURE;
      }
    }

    /*
      open dedicated dmx for cas_non_secure data when cas_mode=2,
      usually, it should be psi/si data,
      however, free audio or free video is not prohibited.
    */
    if (p_ctx->cas_mode == 2
        && p_ctx->flags & DVR_RECORD_FLAG_INDEXED) {

      DVB_DemuxSource_t src = 0;
      if (dvb_get_demux_source(p_ctx->dmx_dev_id, &src) == 0) {
        if (dvb_set_demux_source(p_ctx->dmx2_dev_id, src) == 0) {
          DVR_INFO("%s: dmx2 source set to:%d", __func__, src);
        } else {
          DVR_ERROR("%s: fail to set dmx2 source:%d", __func__, src);
        }
      } else {
        DVR_ERROR("%s: fail to get dmx[%d]'s source ", __func__, p_ctx->dmx_dev_id);
      }

      //p_ctx->dmx2_dev_id = dvr_prop_read_int("vendor.tv.libdvr.indexer.dmx2", p_ctx->dmx2_dev_id);
      //int p_ctx->dmx2_flush_size = dvr_prop_read_int("vendor.tv.libdvr.indexer.dmx2_flush_size", 188 * 256);
      p_ctx->dmx2_ringbuf_size = dvr_prop_read_int("vendor.tv.libdvr.indexer.dmx2_rb_size", 10 * 188 * 1024);

      Record_DeviceOpenParams_t dev_open_params;
      memset((void *)&dev_open_params, 0, sizeof(dev_open_params));
      dev_open_params.dmx_dev_id = p_ctx->dmx2_dev_id;
      //dev_open_params.buf_size = (p_ctx->dmx2_flush_size > 0 ? p_ctx->dmx2_flush_size : RECORD_BLOCK_SIZE);
      dev_open_params.ringbuf_size = p_ctx->dmx2_ringbuf_size;
      dev_open_params.force_fta = 1;

      ret = record_device_open(&p_ctx->dev_handle2, &dev_open_params);
      if (ret != DVR_SUCCESS) {
        DVR_INFO("%s, open record device 2 failed", __func__);
        return DVR_FAILURE;
      }

      for (i = 0; i < params->segment.nb_pids; i++) {
        int sc = _SC(params->segment.pids[i].type);
        ret = record_device_add_pid(sc? p_ctx->dev_handle : p_ctx->dev_handle2,
            params->segment.pids[i].pid);
        DVR_INFO("%s: add pid:%#x%s", __func__, params->segment.pids[i].pid, sc? "(sec)":"");
        DVR_RETURN_IF_FALSE(ret == DVR_SUCCESS);
      }

      ret = record_device_start(p_ctx->dev_handle);
      DVR_RETURN_IF_FALSE(ret == DVR_SUCCESS);

      ret = record_device_start(p_ctx->dev_handle2);
      DVR_RETURN_IF_FALSE(ret == DVR_SUCCESS);

    } else {
      for (i = 0; i < params->segment.nb_pids; i++) {
        ret = record_device_add_pid(p_ctx->dev_handle, params->segment.pids[i].pid);
        DVR_RETURN_IF_FALSE(ret == DVR_SUCCESS);
      }
      ret = record_device_start(p_ctx->dev_handle);
      DVR_RETURN_IF_FALSE(ret == DVR_SUCCESS);

    }
  }

  // coverity[self_assign]
  SEG_CALL_RET(store_info, (p_ctx->segment_handle, &p_ctx->segment_info), ret);
  DVR_RETURN_IF_FALSE(ret == DVR_SUCCESS);

  if (p_ctx->flags & DVR_RECORD_FLAG_INDEXED) {
    /*find the pid/fmt for indexer*/
    int fmt = -1;
    int sc = 0;
    int pid = dvr_indexer_record_find_pid(p_ctx, &params->segment, &fmt, &sc);

    /*start the indexer*/
    if (pid != -1 && fmt != -1) {
      ret = start_indexer(p_ctx, pid, fmt, sc,
          (p_ctx->flags & DVR_RECORD_FLAG_INDEXED_IDR_ONLY)? 1 : 0);
      DVR_RETURN_IF_FALSE(ret == DVR_SUCCESS);

      run_rec_cmds_range(p_ctx, DVR_RECORD_CMD_ENC_CHANGE_SCB);
    }
  }

  if (p_ctx->cryptor) {
    am_crypt_demo_set(p_ctx->cryptor, "tsx_dev", &p_ctx->tse_dmx_dev_id);

    struct {
      DVR_StreamPid_t *streams;
      int count;
    } pids = {
      .streams = params->segment.pids,
      .count = params->segment.nb_pids,
    };

    am_crypt_demo_set(p_ctx->cryptor, "enc_pids", &pids);
  }

  p_ctx->state = DVR_RECORD_STATE_STARTED;
  if (!p_ctx->is_vod)
    pthread_create(&p_ctx->thread, NULL, record_thread, p_ctx);

  return DVR_SUCCESS;
}

int dvr_record_next_segment(DVR_RecordHandle_t handle, DVR_RecordStartParams_t *params, DVR_RecordSegmentInfo_t *p_info)
{
  DVR_RecordContext_t *p_ctx;
  Segment_OpenParams_t open_params;
  int ret = DVR_SUCCESS;
  uint32_t i;
  loff_t pos;

  p_ctx = (DVR_RecordContext_t *)handle;
  for (i = 0; i < MAX_DVR_RECORD_SESSION_COUNT; i++) {
    if (p_ctx == &record_ctx[i])
      break;
  }
  DVR_RETURN_IF_FALSE(p_ctx == &record_ctx[i]);

  DVR_INFO("%s , current state:%d p_ctx->location:%s", __func__, p_ctx->state, p_ctx->location);
  DVR_RETURN_IF_FALSE(p_ctx->state == DVR_RECORD_STATE_STARTED);
  //DVR_RETURN_IF_FALSE(p_ctx->state != DVR_RECORD_STATE_CLOSED);
  DVR_RETURN_IF_FALSE(params);
  DVR_RETURN_IF_FALSE(p_info);
  DVR_RETURN_IF_FALSE(!p_ctx->is_vod);

  SEG_CALL_INIT(&p_ctx->segment_ops);

  /*Stop the on going record segment*/
  //ret = record_device_stop(p_ctx->dev_handle);
  //DVR_RETURN_IF_FALSE(ret == DVR_SUCCESS);

  p_ctx->stop_nolost = 1;
  p_ctx->state = DVR_RECORD_STATE_STOPPED;

  pthread_join(p_ctx->thread, NULL);

  if (p_ctx->last_rec_end_ts_valid)
    p_ctx->last_rec_end_valid = 1;

  //add index file store
  if (SEG_CALL_IS_VALID(update_pts_force)) {
    SEG_CALL_RET_VALID(tell_position, (p_ctx->segment_handle), pos, -1);
    if (pos != -1) {
      SEG_CALL(update_pts_force, (p_ctx->segment_handle, p_ctx->segment_info.duration, pos));
    }
  }

  // coverity[self_assign]
  SEG_CALL_RET(tell_total_time, (p_ctx->segment_handle), p_ctx->segment_info.duration);

  /*Update segment info*/
  memcpy(p_info, &p_ctx->segment_info, sizeof(p_ctx->segment_info));

  // coverity[self_assign]
  SEG_CALL_RET(store_info, (p_ctx->segment_handle, p_info), ret);
  DVR_RETURN_IF_FALSE(ret == DVR_SUCCESS);

  SEG_CALL(store_allInfo, (p_ctx->segment_handle, p_info));

  DVR_INFO("%s dump segment info, id:%lld, nb_pids:%d, duration:%ld ms, size:%zu, nb_packets:%d params->segment.nb_pids:%d",
      __func__, p_info->id, p_info->nb_pids, p_info->duration, p_info->size, p_info->nb_packets, params->segment.nb_pids);

  /*Close current segment*/
  // coverity[self_assign]
  SEG_CALL_RET(close, (p_ctx->segment_handle), ret);
  DVR_RETURN_IF_FALSE(ret == DVR_SUCCESS);

  p_ctx->last_send_size = 0;
  p_ctx->last_send_time = 0;

  /*Open the new record segment*/
  if (SEG_CALL_IS_VALID(open)) {
    memset(&open_params, 0, sizeof(open_params));

    memcpy(open_params.location, p_ctx->location, sizeof(p_ctx->location));
    open_params.segment_id = params->segment.segment_id;
    open_params.mode = SEGMENT_MODE_WRITE;
    open_params.force_sysclock = p_ctx->force_sysclock;

    DVR_INFO("%s: p_ctx->location:%s  params->location:%s", __func__, p_ctx->location,params->location);
    // coverity[self_assign]
    SEG_CALL_RET(open, (&open_params, &p_ctx->segment_handle), ret);
    DVR_RETURN_IF_FALSE(ret == DVR_SUCCESS);

    run_rec_cmds_range(p_ctx, SEGMENT_DATAOUT_CMD_SET_CALLBACK);
  }

  /*process params*/
  {
    //need all params??
    memcpy(&p_ctx->segment_params, &params->segment, sizeof(params->segment));
    /*save current segment info*/
    memset(&p_ctx->segment_info, 0, sizeof(p_ctx->segment_info));
    p_ctx->segment_info.id = params->segment.segment_id;
    memcpy(p_ctx->segment_info.pids, params->segment.pids, params->segment.nb_pids*sizeof(DVR_StreamPid_t));
  }

  p_ctx->segment_info.nb_pids = 0;
  for (i = 0; i < params->segment.nb_pids; i++) {
    switch (params->segment.pid_action[i]) {
      case DVR_RECORD_PID_CREATE:
        DVR_INFO("%s create pid:%d", __func__, params->segment.pids[i].pid);
        ret = record_device_add_pid(p_ctx->dev_handle, params->segment.pids[i].pid);
        p_ctx->segment_info.nb_pids++;
        DVR_RETURN_IF_FALSE(ret == DVR_SUCCESS);
        break;
      case DVR_RECORD_PID_KEEP:
        DVR_INFO("%s keep pid:%d", __func__, params->segment.pids[i].pid);
        p_ctx->segment_info.nb_pids++;
        break;
      case DVR_RECORD_PID_CLOSE:
        DVR_INFO("%s close pid:%d", __func__, params->segment.pids[i].pid);
        ret = record_device_remove_pid(p_ctx->dev_handle, params->segment.pids[i].pid);
        DVR_RETURN_IF_FALSE(ret == DVR_SUCCESS);
        break;
      default:
        DVR_INFO("%s wrong action pid:%d", __func__, params->segment.pids[i].pid);
        return DVR_FAILURE;
    }
  }

  //ret = record_device_start(p_ctx->dev_handle);
  //DVR_RETURN_IF_FALSE(ret == DVR_SUCCESS);

  /*Update segment info*/
  // coverity[self_assign]
  SEG_CALL_RET(store_info, (p_ctx->segment_handle, &p_ctx->segment_info), ret);
  DVR_RETURN_IF_FALSE(ret == DVR_SUCCESS);

  if (p_ctx->pts != ULLONG_MAX) {
    SEG_CALL(update_pts, (p_ctx->segment_handle, p_ctx->pts, 0));
  } else {
    SEG_CALL(update_pts, (p_ctx->segment_handle, 0, 0));
  }

  if (p_ctx->flags & DVR_RECORD_FLAG_INDEXED) {
    //check if indexer pid/fmt changed
    int fmt = -1;
    int sc = 0;
    int pid = dvr_indexer_record_find_pid(p_ctx, &params->segment, &fmt, &sc);

    if (pid != -1 && fmt != -1) {
      if (pid != p_ctx->indexer_pid || fmt != p_ctx->indexer_fmt) {
        if (p_ctx->indexer) {
          dvr_indexer_close(p_ctx->indexer);
          p_ctx->indexer = NULL;
        }
        ret = start_indexer(p_ctx, pid, fmt, sc,
            (p_ctx->flags & DVR_RECORD_FLAG_INDEXED_IDR_ONLY)? 1 : 0);
        DVR_RETURN_IF_FALSE(ret == DVR_SUCCESS);

        run_rec_cmds_range(p_ctx, DVR_RECORD_CMD_ENC_CHANGE_SCB);

        if (p_ctx->last_bctx) {
          DVR_INFO("free bctx(%p)", p_ctx->last_bctx);
          free(p_ctx->last_bctx);
          p_ctx->last_bctx = NULL;
        }
      }
    }
  }

  p_ctx->state = DVR_RECORD_STATE_STARTED;
  pthread_create(&p_ctx->thread, NULL, record_thread, p_ctx);
  return DVR_SUCCESS;
}

int dvr_record_stop_segment(DVR_RecordHandle_t handle, DVR_RecordSegmentInfo_t *p_info)
{
  DVR_RecordContext_t *p_ctx;
  int ret = DVR_SUCCESS;
  uint32_t i;
  loff_t pos = 0;

  p_ctx = (DVR_RecordContext_t *)handle;
  for (i = 0; i < MAX_DVR_RECORD_SESSION_COUNT; i++) {
    if (p_ctx == &record_ctx[i])
      break;
  }
  DVR_RETURN_IF_FALSE(p_ctx == &record_ctx[i]);

  if (p_ctx->segment_handle == NULL) {
    // It seems this stop function has been called twice on the same recording,
    // so just return success.
    return DVR_SUCCESS;
  }

  DVR_INFO("%s , current state:%d p_ctx->location:%s", __func__, p_ctx->state, p_ctx->location);
  DVR_RETURN_IF_FALSE(p_ctx->state != DVR_RECORD_STATE_STOPPED);
  DVR_RETURN_IF_FALSE(p_ctx->state != DVR_RECORD_STATE_CLOSED);
  DVR_RETURN_IF_FALSE(p_info);/*should support NULL*/

  SEG_CALL_INIT(&p_ctx->segment_ops);

  p_ctx->stop_nolost = 0;
  p_ctx->state = DVR_RECORD_STATE_STOPPED;
  if (p_ctx->is_vod) {
    p_ctx->segment_info.duration = 10*1000; //debug, should delete it
  } else {
    pthread_join(p_ctx->thread, NULL);

    ret = record_device_stop(p_ctx->dev_handle);
    //DVR_RETURN_IF_FALSE(ret == DVR_SUCCESS);
    if (ret != DVR_SUCCESS)
      goto end;

    if (record_device_is_valid_handle(p_ctx->dev_handle2)) {
      ret = record_device_stop(p_ctx->dev_handle2);
      if (ret != DVR_SUCCESS)
        goto end;
    }
    //p_ctx->state = DVR_RECORD_STATE_STOPPED;
  }

  //add index file store
  if (SEG_CALL_IS_VALID(update_pts_force)) {
    SEG_CALL_RET_VALID(tell_position, (p_ctx->segment_handle), pos, -1);
    if (pos != -1) {
      SEG_CALL(update_pts_force, (p_ctx->segment_handle, p_ctx->segment_info.duration, pos));
    }
  }

  // coverity[self_assign]
  SEG_CALL_RET(tell_total_time, (p_ctx->segment_handle), p_ctx->segment_info.duration);

  /*Update segment info*/
  memcpy(p_info, &p_ctx->segment_info, sizeof(p_ctx->segment_info));

  // coverity[self_assign]
  SEG_CALL_RET(store_info, (p_ctx->segment_handle, p_info), ret);
  if (ret != DVR_SUCCESS)
    goto end;

  SEG_CALL(store_allInfo, (p_ctx->segment_handle, p_info));

  DVR_INFO("%s dump segment info, id:%lld, nb_pids:%d, duration:%ld ms, size:%zu, nb_packets:%d",
      __func__, p_info->id, p_info->nb_pids, p_info->duration, p_info->size, p_info->nb_packets);

end:
  // coverity[self_assign]
  SEG_CALL_RET(close, (p_ctx->segment_handle), ret);
  p_ctx->segment_handle = NULL;
  DVR_RETURN_IF_FALSE(ret == DVR_SUCCESS);

  if (p_ctx->indexer) {
    dvr_indexer_close(p_ctx->indexer);
    p_ctx->indexer = NULL;

    if (p_ctx->last_bctx) {
      DVR_INFO("free bctx(%p)", p_ctx->last_bctx);
      free(p_ctx->last_bctx);
      p_ctx->last_bctx = NULL;
    }

    if (p_ctx->mctx) {
      DVR_INFO("free mctx(%p)", p_ctx->mctx);
      free(p_ctx->mctx);
      p_ctx->mctx = NULL;
    }
  }

  return DVR_SUCCESS;
}

int dvr_record_resume_segment(DVR_RecordHandle_t handle, DVR_RecordStartParams_t *params, uint64_t *p_resume_size)
{
  DVR_RecordContext_t *p_ctx;
  uint32_t i;
  int ret = DVR_SUCCESS;

  p_ctx = (DVR_RecordContext_t *)handle;
  for (i = 0; i < MAX_DVR_RECORD_SESSION_COUNT; i++) {
    if (p_ctx == &record_ctx[i])
      break;
  }
  DVR_RETURN_IF_FALSE(p_ctx == &record_ctx[i]);
  DVR_RETURN_IF_FALSE(params);
  DVR_RETURN_IF_FALSE(p_resume_size);

  DVR_INFO("%s , current state:%d, resume size:%lld", __func__, p_ctx->state, *p_resume_size);
  ret = dvr_record_start_segment(handle, params);
  DVR_RETURN_IF_FALSE(ret == DVR_SUCCESS);

  p_ctx->segment_info.size = *p_resume_size;

  return DVR_SUCCESS;
}

int dvr_record_get_status(DVR_RecordHandle_t handle, DVR_RecordStatus_t *p_status)
{
  DVR_RecordContext_t *p_ctx;
  int i;

  p_ctx = (DVR_RecordContext_t *)handle;
  for (i = 0; i < MAX_DVR_RECORD_SESSION_COUNT; i++) {
    if (p_ctx == &record_ctx[i])
      break;
  }
  DVR_RETURN_IF_FALSE(p_ctx == &record_ctx[i]);
  DVR_RETURN_IF_FALSE(p_status);

  //lock
  p_status->state = p_ctx->state;
  p_status->info.id = p_ctx->segment_info.id;
  p_status->info.duration = p_ctx->segment_info.duration;
  p_status->info.size = p_ctx->segment_info.size;
  p_status->info.nb_packets = p_ctx->segment_info.size/188;

  return DVR_SUCCESS;
}

int dvr_record_write(DVR_RecordHandle_t handle, void *buffer, uint32_t len)
{
  DVR_RecordContext_t *p_ctx;
  uint32_t i;
  int ret = DVR_SUCCESS;
  int has_pcr;

  p_ctx = (DVR_RecordContext_t *)handle;
  for (i = 0; i < MAX_DVR_RECORD_SESSION_COUNT; i++) {
    if (p_ctx == &record_ctx[i])
      break;
  }
  DVR_RETURN_IF_FALSE(p_ctx == &record_ctx[i]);
  DVR_RETURN_IF_FALSE(buffer);
  DVR_RETURN_IF_FALSE(len);

  SEG_CALL_INIT(&p_ctx->segment_ops);

  has_pcr = record_do_pcr_index(p_ctx, buffer, len);
  if (has_pcr == 0) {
    /* Pull VOD record should use PCR time index */
    DVR_INFO("%s has no pcr, can NOT do time index", __func__);
  }
  // coverity[self_assign]
  SEG_CALL_RET(write, (p_ctx->segment_handle, buffer, len), ret);
  if (ret != len) {
    DVR_INFO("%s write error ret:%d len:%d", __func__, ret, len);
  }
  p_ctx->segment_info.size += len;
  p_ctx->segment_info.nb_packets = p_ctx->segment_info.size/188;

  return DVR_SUCCESS;
}

int dvr_record_set_encrypt_callback(DVR_RecordHandle_t handle, DVR_CryptoFunction_t func, void *userdata)
{
  DVR_RecordContext_t *p_ctx;
  uint32_t i;

  p_ctx = (DVR_RecordContext_t *)handle;
  for (i = 0; i < MAX_DVR_RECORD_SESSION_COUNT; i++) {
    if (p_ctx == &record_ctx[i])
      break;
  }
  DVR_RETURN_IF_FALSE(p_ctx == &record_ctx[i]);
  DVR_RETURN_IF_FALSE(func);

  DVR_INFO("%s , current state:%d", __func__, p_ctx->state);
  DVR_RETURN_IF_FALSE(p_ctx->state != DVR_RECORD_STATE_STARTED);
  DVR_RETURN_IF_FALSE(p_ctx->state != DVR_RECORD_STATE_CLOSED);

  p_ctx->enc_func = func;
  p_ctx->enc_userdata = userdata;
  return DVR_SUCCESS;
}

int dvr_record_set_secure_buffer(DVR_RecordHandle_t handle, uint8_t *p_secure_buf, uint32_t len)
{
  DVR_RecordContext_t *p_ctx;
  uint32_t i;
  int ret = DVR_SUCCESS;

  p_ctx = (DVR_RecordContext_t *)handle;
  for (i = 0; i < MAX_DVR_RECORD_SESSION_COUNT; i++) {
    if (p_ctx == &record_ctx[i])
      break;
  }
  DVR_RETURN_IF_FALSE(p_ctx == &record_ctx[i]);
  DVR_RETURN_IF_FALSE(p_secure_buf);
  DVR_RETURN_IF_FALSE(len);

  DVR_INFO("%s , current state:%d", __func__, p_ctx->state);
  DVR_RETURN_IF_FALSE(p_ctx->state != DVR_RECORD_STATE_STARTED);
  DVR_RETURN_IF_FALSE(p_ctx->state != DVR_RECORD_STATE_CLOSED);

  ret = record_device_set_secure_buffer(p_ctx->dev_handle, &p_secure_buf, len);
  DVR_RETURN_IF_FALSE(ret == DVR_SUCCESS);

  p_ctx->is_secure_mode = 1;
  p_ctx->secbuf_size = len;
  p_ctx->secbuf = (size_t)p_secure_buf;
  return ret;
}

int dvr_record_is_secure_mode(DVR_RecordHandle_t handle)
{
  DVR_RecordContext_t *p_ctx;
  uint32_t i;
  int ret = DVR_SUCCESS;

  p_ctx = (DVR_RecordContext_t *)handle;
  for (i = 0; i < MAX_DVR_RECORD_SESSION_COUNT; i++) {
    if (p_ctx == &record_ctx[i])
      break;
  }

  DVR_RETURN_IF_FALSE(p_ctx == &record_ctx[i]);

  if (p_ctx->is_secure_mode == 1)
    ret = 1;
  else
    ret = 0;
  return ret;
}

int dvr_record_discard_coming_data(DVR_RecordHandle_t handle, DVR_Bool_t discard)
{
  DVR_RecordContext_t *p_ctx;
  int i;

  p_ctx = (DVR_RecordContext_t *)handle;
  for (i = 0; i < MAX_DVR_RECORD_SESSION_COUNT; i++) {
    if (p_ctx == &record_ctx[i])
      break;
  }
  DVR_RETURN_IF_FALSE(p_ctx == &record_ctx[i]);

  if (p_ctx->discard_coming_data != discard) {
    p_ctx->discard_coming_data = discard;
    if (discard) {
      DVR_WARN("%s, start discarding coming data. discard:%d",__func__,discard);
    } else {
      DVR_WARN("%s, finish discarding coming data. discard:%d",__func__,discard);
    }
  }

  return DVR_TRUE;
}

int dvr_record_ioctl(DVR_RecordHandle_t handle, unsigned int cmd, void *data, size_t size)
{
  DVR_RecordContext_t *p_ctx;
  int ret = DVR_SUCCESS;
  int i;

  p_ctx = (DVR_RecordContext_t *)handle;
  for (i = 0; i < MAX_DVR_RECORD_SESSION_COUNT; i++) {
    if (p_ctx == &record_ctx[i])
      break;
  }
  DVR_RETURN_IF_FALSE(p_ctx == &record_ctx[i]);

  SEG_CALL_INIT(&p_ctx->segment_ops);

  if (SEG_CALL_IS_VALID(ioctl)) {
    if (p_ctx->segment_handle) {
      // coverity[self_assign]
      SEG_CALL_RET(ioctl, (p_ctx->segment_handle, cmd, data, size), ret);
    }
  }

  int exists = 0;
  /* Indexer will use rec_ctrls instead of segment_ctrl. */
  if (cmd == DVR_RECORD_CMD_ENC_CHANGE_SCB) {

    DVR_Control_t *pc;
    list_for_each_entry(pc, &p_ctx->rec_ctrls, head) {
      if (pc->cmd & DVR_RECORD_CMD_ENC_CHANGE_SCB) {
        memcpy(pc->data, data, size);
        pc->size = size;
        exists = 1;
        break;
      }
    }

    if (exists) {
        memcpy(pc->data, data, size);
        pc->size = size;
        DVR_INFO("%s, save ctrl[DVR_RECORD_CMD_ENC_CHANGE_SCB]: %d", __func__, * ((int*)data));
        run_rec_cmds_range(p_ctx, DVR_RECORD_CMD_ENC_CHANGE_SCB);
    }
  }


  if ((cmd == DVR_RECORD_CMD_ENC_CHANGE_SCB && !exists) || cmd != DVR_RECORD_CMD_ENC_CHANGE_SCB) {
    DVR_Control_t *ctrl = (DVR_Control_t *)calloc(1, sizeof(DVR_Control_t));
    if (ctrl) {
      ctrl->cmd = cmd;
      if (size) {
        void *pdata = malloc(size);
        if (pdata) {
          memcpy(pdata, data, size);
          ctrl->data = pdata;
          ctrl->size = size;
        } else {
          free(ctrl);
          ctrl = NULL;
        }
      }
    }
    if (ctrl) {
      list_add_tail(&ctrl->head, &p_ctx->rec_ctrls);
      DVR_INFO("%s, save ctrl[cmd:%d]", __func__, ctrl->cmd);
      ret = DVR_SUCCESS;
    }
  }
  return ret;
}
