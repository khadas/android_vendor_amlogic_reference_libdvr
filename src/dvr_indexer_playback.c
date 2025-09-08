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
#include <errno.h>

#include "dvr_types.h"
#include "dvr_playback.h"

#include "dvr_indexer_playback.h"
#include "dvr_indexer_playback_inner.h"

#define INDEXER_PB_LOG_TAG "libdvr-pb-indexer"
#define log_inf(...) DVR_LOG_PRINT(LOG_LV_INFO, INDEXER_PB_LOG_TAG, __VA_ARGS__)
#define log_err(...) DVR_LOG_PRINT(LOG_LV_ERROR, INDEXER_PB_LOG_TAG, __VA_ARGS__)


#define anchor_seg(_ctx, _a) ((_ctx)->seg_idxes[(_a)->segi].seg)
#define anchor_seg_size(_ctx, _a) ((_ctx)->seg_idxes[(_a)->segi].size)
#define anchor_offset(_ctx, _a) ((_a)->frag->idxes[(_a)->pos].offset)
#define anchor_time(_ctx, _a) ((_a)->frag->idxes[(_a)->pos].time)

#define IS_FB(_speed) ((_speed) <= -1.0f)

static uint32_t time_get_clock(void)
{
  struct timespec ts;
  uint32_t ms;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  ms = (uint32_t)(ts.tv_sec*1000+ts.tv_nsec/1000000);
  return ms;
}

static inline void set_anchor(dvr_indexer_anchor_t *pa, int segi, dvr_indexer_idxes_frag_t *frag, int pos)
{
  pa->segi = segi;
  pa->frag = frag;
  pa->pos = pos;
}

/*fis: fragment idxes*/
#if 0
static dvr_indexer_idx_t *fis_idx_at(dvr_indexer_idxes_frag_t *fis, int i)
{
  size_t cnt = 0;
  size_t cnt_last = 0;

  while (fis) {
    cnt_last = cnt;
    cnt += fis->cnt;

    if (cnt > i)
      break;

    fis = fis->next;
  }
  //log_inf("xxx ->fis[%d], i:%d, cnt_last:%d", i - cnt_last, i, cnt_last);
  return &fis->idxes[i - cnt_last];
}
#endif
/*
  feed this idxes fragment
  ret: new idx parsed
  ret: new data duration/size
*/
static size_t frag_load(dvr_indexer_idxes_frag_t *pif, FILE *fp,
    uint32_t *data_dur, loff_t *data_size, loff_t *parsed_pos)
{
  char buf[256];
  char value[256];
  uint64_t pts = 0;
  loff_t offset = 0;
  int flags = 0;
  char *p1, *p2;
  int parse_fail = 0;

  dvr_indexer_idx_t *idx = NULL;

  int cnt_pre = pif->cnt;

  memset(buf, 0, sizeof(buf));

  while (fgets(buf, sizeof(buf), fp) != NULL) {

    if (buf[0] == 0xa && buf[1] == 0)
      continue;

    pts = 0;

    memset(value, 0, sizeof(value));
    if ((p1 = strstr(buf, "time="))) {
      p1 += 5;
      if ((p2 = strstr(p1, ","))) {
        memcpy(value, p1, p2 - p1);
        errno = 0;
        pts = strtoull(value, NULL, 10);
        if (pts == 0 && errno == EINVAL)
          parse_fail = 1;
      } else {
        parse_fail = 1;
      }
    } else {
      parse_fail = 1;
    }

/*
    real_pts = 0;
    memset(value, 0, sizeof(value));
    if ((p1 = strstr(buf, "pts="))) {
      p1 += 4;
      if ((p2 = strstr(buf, ","))) {
        memcpy(value, p1, p2 - p1);
        real_pts = strtoull(value, NULL, 16);
      }
    }
*/

    flags = 0;

    if (!parse_fail) {
      memset(value, 0, sizeof(value));
      if ((p1 = strstr(buf, "f="))) {
        p1 += 2;
        if ((p2 = strstr(p1, ","))) {
          memcpy(value, p1, p2 - p1);
          errno = 0;
          flags = strtoul(value, NULL, 16);
          //"flags" is optional
          //if (flags == 0 && errno == EINVAL)
          //  parse_fail = 1;
        }
      }
    }

    offset = 0;

    if (!parse_fail) {
      memset(value, 0, sizeof(value));
      if ((p1 = strstr(buf, "offset="))) {
        p1 += 7;
        if ((p2 = strstr(p1, "}"))) {
          memcpy(value, p1, p2 - p1);
          errno = 0;
          offset = strtoull(value, NULL, 10);
          if (offset == 0 && errno == EINVAL)
            parse_fail = 1;
        }
      }
    }

    if (parse_fail) {
      log_inf("idx parse fail: [0]=%02x, %s", buf[0], buf);
      break;
    }

    idx = &pif->idxes[pif->cnt];
    idx->time = pts;
    idx->offset = offset;
    idx->flags = flags;

    pif->cnt++;

    log_inf("time=%llu, offset=%lld, f:%x\n", pts, offset, flags);

    memset(buf, 0, sizeof(buf));

    if (pif->cnt >= pif->max)
      break;
  }

  size_t parsed = pif->cnt - cnt_pre;

  if (parsed) {
    if (data_dur)
      *data_dur = pif->idxes[pif->cnt-1].time;
    if (data_size)
      *data_size = pif->idxes[pif->cnt-1].offset;
    if (parsed_pos)
      *parsed_pos = ftell(fp) - (parse_fail? strlen(buf) : 0);
  }

  return parsed;
}

static size_t fis_load(dvr_indexer_idxes_frag_t **ppfrag, int load_req, FILE *fp,
    uint32_t *data_dur, loff_t *data_size, loff_t *parsed_pos)
{
  //TODO:
  //TODO: update from increasing idx file
  //TODO:

  int loaded = 0;
  uint32_t data_dur_loaded = 0;
  loff_t data_size_loaded = 0;
  loff_t parsed_pos_loaded = 0;

  int left = load_req;

  while (left) {

    dvr_indexer_idxes_frag_t *pf = NULL;
    int req_new_frag = 0;

    pf = *ppfrag;

    /*prepare load dst*/
    if (!pf) {//init
      req_new_frag = 1;

    } else {//may add
      if (pf->prev != pf)
        pf = pf->prev;

      if (pf->cnt >= pf->max)
        req_new_frag = 1;
    }

    /*alloc mem if required*/
    if (req_new_frag) {
      dvr_indexer_idxes_frag_t *pf_new = NULL;

      #define MAX_FRAG_LOAD (8 * 1024)
      int max = (load_req > MAX_FRAG_LOAD)? load_req : MAX_FRAG_LOAD;

      pf_new = calloc(1, sizeof(dvr_indexer_idxes_frag_t) + max * sizeof(dvr_indexer_idx_t));
      if (!pf_new) {
        log_err("load_idxes: mem fail");
        break;
      }

      frag_init(pf_new, max);

      if (!pf) {
        *ppfrag = pf_new;
      } else {
        pf_new->prev = pf;
        pf_new->next = pf->next;
        pf->next = pf_new;
        (*ppfrag)->prev = pf_new;
      }

      log_inf("load_idxes: new fragment(max:%d) linked", max);

      pf = pf_new;
    }

    size_t tmp_loaded = 0;
    uint32_t tmp_dur = 0;
    loff_t tmp_size = 0;
    loff_t tmp_pos = 0;

    tmp_loaded = frag_load(pf, fp, &tmp_dur, &tmp_size, &tmp_pos);

    if (tmp_loaded) {
      loaded += tmp_loaded;
      data_dur_loaded = tmp_dur;
      data_size_loaded = tmp_size;
      parsed_pos_loaded = tmp_pos;

      //log_err("xxx ->dur:%d", tmp_dur);

      if (left > 0)
        left -= tmp_loaded;
      else
        break;

    } else {

      /*nothing to load or load fail*/
      break;
    }
  }

  if (data_dur)
    *data_dur = data_dur_loaded;
  if (data_size)
    *data_size = data_size_loaded;
  if (parsed_pos)
    *parsed_pos = parsed_pos_loaded;

  return loaded;
}

static void fis_unload(dvr_indexer_idxes_frag_t *pfrag)
{
  if (!pfrag)
    return;

  dvr_indexer_idxes_frag_t *tmp = pfrag->next;

  while (tmp != pfrag) {
    pfrag->next = tmp->next;
    free(tmp);
    tmp = pfrag->next;
  }

  free(pfrag);
}

static void load_idxes(dvr_indexer_seg_idxes_t *idxes, uint64_t seg, loff_t offset, dvr_indexer_fffb_ctx_t *ctx)
{
  int ret = 0;
  int line = 0;

  #define MAX_SEGMENT_PATH_SIZE (DVR_MAX_LOCATION_SIZE + 32)

  char fname[MAX_SEGMENT_PATH_SIZE];

  log_inf("load_idxes: seg:%llx, off:%llx", seg, offset);

  snprintf(fname, sizeof(fname), "%s-%04llu.idx", ctx->seg_location, seg);
  FILE* fp = fopen(fname, "r");
  if (fp == NULL) {
    log_err("load_idxes: fail to open file: %s", fname);
    return;
  }

  ret = fseek(fp, offset, SEEK_SET);

  if (offset == 0) {
    char buf[256];
    while (fgets(buf, sizeof(buf), fp) != NULL)
      line++;

    ret = fseek(fp, offset, SEEK_SET);
  } else {

    line = -1;
  }

  uint32_t data_dur = 0;
  loff_t data_size = 0;
  loff_t pos = 0;

  size_t loaded = fis_load(&idxes->frags, line, fp, &data_dur, &data_size, &pos);

  if (loaded) {
    idxes->cnt += loaded;
    idxes->dur = data_dur;
    idxes->size = data_size;
    idxes->seg = seg;
    idxes->parsed_pos = pos;
  }

  fclose(fp);

  log_inf("load_idxes: seg:%#llx, %d/%d new idxes loaded, t_last:%d, p_last:%#llx",
      seg, loaded, idxes->cnt, idxes->dur, idxes->parsed_pos);
}

static void unload_idxes(dvr_indexer_seg_idxes_t *idxes)
{
  log_inf("unload_idxes: seg:%#llx, cnt:%d", idxes->seg, idxes->cnt);
  fis_unload(idxes->frags);
  idxes->frags = NULL;
  idxes->cnt = 0;
}

static void reset_anchors_if_segi(dvr_indexer_fffb_ctx_t *ctx, int segi)
{
  //reset anchors
  #define reset_anchor_if_segi(_a, _segi) do\
    {\
      if ((_a)->segi == (_segi))\
        reset_anchor(_a);\
    } while(0)

  reset_anchor_if_segi(&ctx->anchor_start, segi);
  reset_anchor_if_segi(&ctx->anchor_last, segi);
  reset_anchor_if_segi(&ctx->anchor_step, segi);
  reset_anchor_if_segi(&ctx->anchor_next, segi);
}

/*ret: dur lost*/
static int shift_idxes(dvr_indexer_fffb_ctx_t *ctx, int src, int dst)
{
  dvr_indexer_seg_idxes_t *idxes = &ctx->seg_idxes[0];
  int dur = idxes[dst].dur;

  unload_idxes(&idxes[dst]);

  if (idxes_loaded(&idxes[dst]))
    reset_anchors_if_segi(ctx, dst);

  idxes[dst] = idxes[src];

  /*reset src*/
  idxes[src].cnt = 0;
  idxes[src].dur = 0;
  idxes[src].frags = NULL;
  idxes[src].seg = -1;

  //reset anchors
  #define set_anchor_if_segi(_a, _segi, _new_segi) do\
    {\
      if ((_a)->segi == (_segi))\
        (_a)->segi = (_new_segi);\
    } while(0)

  set_anchor_if_segi(&ctx->anchor_start, src, dst);
  set_anchor_if_segi(&ctx->anchor_last, src, dst);
  set_anchor_if_segi(&ctx->anchor_step, src, dst);
  set_anchor_if_segi(&ctx->anchor_next, src, dst);

  return dur;
}

/*-1:error, -2:eof/bof*/
static int update_idxes(dvr_indexer_fffb_ctx_t *ctx)
{
  dvr_indexer_seg_idxes_t *seg_idxes = &ctx->seg_idxes[0];

  if (!anchor_valid(&ctx->anchor_last)) {
    log_err("update_idxes: idxes not init");
    return -1;
  }

  int dir = IS_FB(ctx->speed) ? -1 : 1;

  /*reset the last_miss if speed changed*/
  if (ctx->last_speed == _INVALID_SPEED) {

    ctx->last_speed = ctx->speed;

  } else if (ctx->speed != ctx->last_speed) {

    log_inf("update_idxes: reset last_miss, speed: %f->%f",
        ctx->last_speed, ctx->speed);

    ctx->last_speed = ctx->speed;

    ctx->last_miss = 0;
  }

  if (ctx->last_miss) {

    dvr_indexer_seg_idxes_t *last_idxes = &seg_idxes[ctx->anchor_last.segi];

    int changed = ctx->segment_changed(ctx->playback, last_idxes->seg, last_idxes->dur);

    if (changed == 1) {

      /*load update*/
      load_idxes(last_idxes, last_idxes->seg, last_idxes->parsed_pos, ctx);

      ctx->last_miss = 0;

    } else if (changed == -1) {

      //TODO: fix me: segment delete
      reset_anchors_if_segi(ctx, ctx->anchor_last.segi);
      unload_idxes(last_idxes);

    } else {

      uint64_t seg_next =
          ctx->segment_ready(ctx->playback, seg_idxes[ctx->anchor_last.segi].seg, dir);

      int segi_to_load = (dir > 0)? 1 : 0;

      if (seg_next != UINT64_MAX) {
        /*load new*/

        if (ctx->anchor_last.segi == segi_to_load) {
          //ff: shift left: [1]->[0]
          //fb: shift right: [0]->[1]
          if (dir > 0)
            shift_idxes(ctx, 1/*from*/, 0/*to*/);
          else
            shift_idxes(ctx, 0/*from*/, 1/*to*/);
        }

        if (!idxes_loaded(&seg_idxes[segi_to_load]))
          load_idxes(&seg_idxes[segi_to_load], seg_next, 0, ctx);
        else
          load_idxes(&seg_idxes[segi_to_load], seg_next, seg_idxes[segi_to_load].parsed_pos, ctx);

        ctx->last_miss = 0;

      } else {

          /*reached end*/
          log_inf("update_idxes: reached %s", (dir > 0)? "end" : "beginning");
          return -2;
      }
    }
  }

  return 0;
}


/*ret: -1:a1<a2, 0:a1=a2, 1:a1>a2*/
static int anchor_cmp(dvr_indexer_anchor_t *a1, dvr_indexer_anchor_t *a2)
{
  if (a1->segi > a2->segi)
    return 1;
  if (a1->segi == a2->segi) {
    if (a1->pos > a2->pos)
      return 1;
    if (a1->pos == a2->pos)
      return 0;
    return -1;
  }
  return -1;
}

static int time_diff(dvr_indexer_fffb_ctx_t *ctx, dvr_indexer_anchor_t *from, dvr_indexer_anchor_t *to)
{
  dvr_indexer_seg_idxes_t *idxes = &ctx->seg_idxes[0];
  uint32_t to_time = anchor_time(ctx, to);
  uint32_t from_time = anchor_time(ctx, from);
  int diff = 0;

  if (from->segi == to->segi) {
    diff = to_time - from_time;
  } else {
    int cmp = anchor_cmp(from, to);
    if (cmp < 0)//from < to
      diff = to_time + (idxes[from->segi].dur - from_time);
    else if (cmp > 0)//from > to
      diff = -(from_time + (idxes[to->segi].dur - to_time));
  }

  return diff;
}

/*must: to>from*/
static loff_t size_diff(dvr_indexer_fffb_ctx_t *ctx, dvr_indexer_anchor_t *from, dvr_indexer_anchor_t *to)
{
  dvr_indexer_seg_idxes_t *idxes = &ctx->seg_idxes[0];
  loff_t to_offset = anchor_offset(ctx, to);
  loff_t from_offset = anchor_offset(ctx, from);
  loff_t diff = 0;

  if (from->segi == to->segi)
    diff = to_offset - from_offset;
  else
    diff = to_offset + (idxes[from->segi].size - from_offset);

  return diff;
}

/*
  find the frame after the anext
  ret: -1=miss, 0=pass, 1=hit
*/
static int find_asize(dvr_indexer_fffb_ctx_t *ctx, dvr_indexer_anchor_t *asize)
{
  dvr_indexer_anchor_t *anext = &ctx->anchor_next;
  int segi = anext->segi;
  dvr_indexer_idxes_frag_t *frag = anext->frag;
  int pos = anext->pos;
  dvr_indexer_idxes_frag_t *fis;
  int i;
  int pass = 0;

  reset_anchor(asize);

again:
#if 0
  if (idxes_loaded(&ctx->seg_idxes[segi])) {
    fis = ctx->seg_idxes[segi].frags;
    for (i = pos + 1; i < ctx->seg_idxes[segi].cnt; i++) {
      if (is_frame(fis_idx_at(fis, i))) {
        set_anchor(asize, segi, i);
        break;
      }
    }
    if (i < ctx->seg_idxes[segi].cnt)
      pass = 1;
  }
#else
  if (idxes_loaded(&ctx->seg_idxes[segi])) {

    i = pos + 1;
    do {
      for (; i < frag->cnt; i++) {
        if (is_frame(&frag->idxes[i])) {
          set_anchor(asize, segi, frag, i);
          goto next;
        }
      }
      frag = frag->next;
      i = 0;
    } while (frag_iter_valid(ctx->seg_idxes[segi].frags, frag));

  }
next:
#endif

  if (!anchor_valid(asize)) {
    if (pass) {
      //pass
      return 0;

    } else if (segi == 0) {
      segi = 1;
      pos = -1;
      frag = ctx->seg_idxes[segi].frags;
      goto again;

    } else {
      //miss
      return -1;
    }
  }

  return 1;//hit
}

/*
  find the iframe before(forward) t_next, iframe_time < t_next
  ret: -1=miss, 0=pass, 1=hit
*/
static int find_anext_ff(dvr_indexer_fffb_ctx_t *ctx, int t_next, dvr_indexer_anchor_t *anext, int force)
{
  dvr_indexer_anchor_t *alast = &ctx->anchor_last;
  int segi = alast->segi;
  int pos = alast->pos;
  dvr_indexer_idxes_frag_t *frag = alast->frag;

  dvr_indexer_idxes_frag_t *fis;
  dvr_indexer_anchor_t atmp;
  int i;
  int pass = 0;
  int time_exceeded = 0;

  reset_anchor(anext);

again:
#if 0
  if (idxes_loaded(&ctx->seg_idxes[segi])) {
    fis = ctx->seg_idxes[segi].frags;
    for (i = pos + 1; i < ctx->seg_idxes[segi].cnt; i++) {
      dvr_indexer_idx_t *idx = fis_idx_at(fis, i);

      if (is_frame(idx)) {

        set_anchor(&atmp, segi, i);
        if (abs(time_diff(ctx, &ctx->anchor_start, &atmp)) <= abs(t_next)) {
          if (is_frame_i(idx))
            set_anchor(anext, segi, i);
        } else {
          break;//time exceeded
        }
      }
    }
    if (i < ctx->seg_idxes[segi].cnt)
      pass = 1;
  }
#else
  if (idxes_loaded(&ctx->seg_idxes[segi])) {
    i = pos + 1;
    do {
      for (; i < frag->cnt; i++) {
        if (is_frame(&frag->idxes[i])) {

          set_anchor(&atmp, segi, frag, i);
          if (abs(time_diff(ctx, &ctx->anchor_start, &atmp)) <= abs(t_next)) {
            if (is_frame_i(&frag->idxes[i]))
              set_anchor(anext, segi, frag, i);
          } else {
            time_exceeded = 1;
            goto next;//time exceeded
          }
        }
      }
      frag = frag->next;
      i = 0;
    } while (frag_iter_valid(ctx->seg_idxes[segi].frags, frag));

  }
next:
#endif

  if (!anchor_valid(anext)) {
    if (time_exceeded || pass) {

      if (force) {
        set_anchor(anext, segi, frag, i);
        return 1;//force hit
      }

      //pass
      return 0;

    } else if (segi == 0) {
      segi = 1;
      pos = -1;
      frag = ctx->seg_idxes[segi].frags;
      goto again;

    } else {
      //miss
      return -1;
    }
  }

  return 1/*hit*/;
}

/*
  find the iframe after(backward) t_next, iframe_time <= t_next
  ret: -1=miss, 0=pass, 1=hit
*/
static int find_anext_fb(dvr_indexer_fffb_ctx_t *ctx, int t_next, dvr_indexer_anchor_t *anext, int force)
{
  dvr_indexer_anchor_t *alast = &ctx->anchor_last;
  int segi = alast->segi;
  int pos = alast->pos;
  dvr_indexer_idxes_frag_t *frag = alast->frag;

  dvr_indexer_idxes_frag_t *fis;
  dvr_indexer_anchor_t atmp;
  int i;
  int pass = 0;
  int time_exceeded = 0;

  reset_anchor(anext);

again:
#if 0
  if (idxes_loaded(&ctx->seg_idxes[segi])) {
    fis = ctx->seg_idxes[segi].frags;
    for (i = pos - 1; i >= 0; i--) {
      dvr_indexer_idx_t *idx = fis_idx_at(fis, i);

      if (is_frame(idx)) {

        set_anchor(&atmp, segi, i);
        if (abs(time_diff(ctx, &ctx->anchor_start, &atmp)) <= abs(t_next)) {
          if (is_frame_i(idx))
            set_anchor(anext, segi, i);
        } else {
          break;//time exceeded
        }
      }
    }
    if (i >= 0)
      pass = 1;
  }
#else
  if (idxes_loaded(&ctx->seg_idxes[segi])) {
    i = pos - 1;
    do {
      for (; i >= 0; i--) {
        if (is_frame(&frag->idxes[i])) {

          set_anchor(&atmp, segi, frag, i);
          if (abs(time_diff(ctx, &ctx->anchor_start, &atmp)) <= abs(t_next)) {
            if (is_frame_i(&frag->idxes[i]))
              set_anchor(anext, segi, frag, i);
          } else {
            time_exceeded = 1;
            goto next;//time exceeded
          }
        }
      }
      frag = frag->prev;
      i = frag->cnt - 1;
    } while (frag_iter_valid(ctx->seg_idxes[segi].frags, frag));
  }
next:
#endif

  if (!anchor_valid(anext)) {
    if (time_exceeded || pass) {

      if (force) {
        set_anchor(anext, segi, frag, i);
        return 1;//force hit
      }

      //pass
      return 0;

    } else if (segi == 1) {
      segi = 0;
      pos = idxes_loaded(&ctx->seg_idxes[segi])? ctx->seg_idxes[segi].cnt - 1 : 1;
      frag = idxes_loaded(&ctx->seg_idxes[segi])? ctx->seg_idxes[segi].frags->prev : NULL;
      goto again;

    } else {
      //miss
      return -1;
    }
  }

  return 1/*hit*/;
}

/*
  find the next step and size in idxes
  ret: -1=miss, 0=pass, 1=hit
*/
static int step_idx(dvr_indexer_fffb_ctx_t *ctx, int t_next, int force)
{
  dvr_indexer_anchor_t *alast = &ctx->anchor_last;
  dvr_indexer_anchor_t *anext = &ctx->anchor_next;
  dvr_indexer_anchor_t *asize = &ctx->anchor_size;

  int ret = 0;

  reset_anchor(asize);

  /*find the anext and asize*/
  /*FF: |...I(alast)...I(anext)X(asize)X(break)..............|*/
  /*FB: |..............X(break)I(anext)X(asize)...I(alast)...|*/

  int ff = (t_next >= 0.0f)? 1 : 0;

  if (ff)
    ret = find_anext_ff(ctx, t_next, anext, force);
  else
    ret = find_anext_fb(ctx, t_next, anext, force);

  if (ret == 1) {
    ret = find_asize(ctx, asize);

    if (ret == 1) {
      ctx->anchor_step = *anext;
      ctx->step_size = size_diff(ctx, anext, asize);

      log_inf("step_idx(%c): %shit: tnext:%c%d=%d, (s:%llx, t:%d, p:%llx, size:%zx), (alast:%d/%d, anext:%d/%d, asize:%d/%d)\n",
          ff?'f':'b',
          force? "(force)":"",
          (t_next < 0)? ' ':'+',
          t_next,
          anchor_time(ctx, alast) + t_next,
          anchor_seg(ctx, anext),
          anchor_time(ctx, anext),
          anchor_offset(ctx, anext),
          ctx->step_size,
          alast->segi, alast->pos,
          anext->segi, anext->pos,
          asize->segi, asize->pos);
      return 1;
    }
  }

  if (ret == 0) {
    reset_anchor(&ctx->anchor_step);

    log_inf("step_idx(%c): pass: tnext:%c%d=%d, alast:%d/%d",
        ff?'f':'b',
        (t_next < 0)? ' ' : '+',
        t_next,
        anchor_time(ctx, alast) + t_next,
        alast->segi, alast->pos);

  } else if (ret == -1) {

    ctx->last_miss = 1;

    log_inf("step_idx(%c): miss: tnext:%c%d=%d, alast:%d/%d(%llx/%d), anext:%d/%d, asize:%d/%d",
        ff?'f':'b',
        (t_next < 0)? ' ' : '+',
        t_next,
        anchor_time(ctx, alast) + t_next,
        alast->segi, alast->pos,
        anchor_seg(ctx, alast),
        anchor_time(ctx, alast),
        anchor_valid(anext)? anext->segi : -1, anchor_valid(anext)? anext->pos : -1,
        anchor_valid(asize)? asize->segi : -1, anchor_valid(asize)? asize->pos : -1);
  }
  return ret;
}

static void init_read(dvr_indexer_fffb_ctx_t *ctx)
{
  ctx->read_size = 0;
  ctx->output = 0;
  ctx->read_curr = 0;
  ctx->output_curr = 0;
}

#define block_start(_ctx, _off) ((_off) - (_off) % ((_ctx)->block_size))

static int fffb_step_read(dvr_indexer_fffb_ctx_t *ctx, int blk)
{
  //fix for cross-seg done.
  //fix for block done
  //fix for secure buffer done
  //fix for cross-blk done

  /*request segment data from [anchor_step] to [anchor_size] */

  /*
    find the current data to read, [seg,offset,size],
    may round to several blocks

    totally want: step_size,
    read already: read_size,
  */
  ctx->seg = anchor_seg(ctx, &ctx->anchor_step);
  ctx->offset = anchor_offset(ctx, &ctx->anchor_step);
  int to_read = 0;
  loff_t seg_size = anchor_seg_size(ctx, &ctx->anchor_step);

  loff_t seg_size_avail = seg_size - ctx->offset;

  if (ctx->read_size > seg_size_avail) {
    /*seg changed from [anchor_step] to [anchor_size]*/
    ctx->seg = anchor_seg(ctx, &ctx->anchor_size);
    ctx->offset = ctx->read_size - seg_size_avail;
    seg_size = anchor_seg_size(ctx, &ctx->anchor_step);

  } else {//seg not changed
    ctx->offset += ctx->read_size;
  }

  loff_t size_left = ctx->step_size - ctx->read_size;

  to_read = size_left;

  //seg constraints
  if (size_left > seg_size)
    to_read = seg_size;

  //blk constraints
  if (blk) {
    size_t blk_size_avail = ctx->block_size - (ctx->offset - block_start(ctx, ctx->offset));
    if (size_left > blk_size_avail)
      to_read = blk_size_avail;
  }

  //start read
  if (blk) {

    ctx->buf = realloc(ctx->buf, ctx->block_size);

    //read block_size, or none
    int read_size = ctx->request_segment_data(ctx->playback,
          ctx->seg,
          block_start(ctx, ctx->offset),
          ctx->buf,
          ctx->block_size,
          1/*full*/);

    if (read_size == ctx->block_size) {
      ctx->read_curr = to_read;
      ctx->read_size += to_read;
    }

    log_inf("fffb_read: load seg:%llx, off:%llx, read:%#x/%#x, total:%#x blk[%x@%llx]",
        ctx->seg,
        ctx->offset,
        to_read,
        ctx->read_size,
        ctx->step_size,
        read_size,
        block_start(ctx, ctx->offset));

  } else {

    ctx->buf = realloc(ctx->buf, to_read);

    ctx->read_curr = ctx->request_segment_data(ctx->playback,
          ctx->seg,
          ctx->offset,
          ctx->buf,
          to_read,
          0/*not full*/);

    ctx->read_size += ctx->read_curr;

    log_inf("fffb_read: load seg:%llx, off:%llx, read:%#x/%#x, total:%#x",
        ctx->seg,
        ctx->offset,
        to_read,
        ctx->read_size,
        ctx->step_size);
  }

  log_inf("fffb_read: read_size:%#x, output:%#x, to output?", ctx->read_size, ctx->output);

  ctx->output_curr = 0;

  return ctx->read_curr;
}

static int fffb_step_output(dvr_indexer_fffb_ctx_t *ctx, dvr_io_t *io, int blk,
    int (*decrypt)(void *playback, dvr_io_t *, DVR_CryptoParams_t *))
{
  //start output
  if (ctx->read_size && ctx->read_size > ctx->output) {

    size_t to_output = ctx->read_size - ctx->output;

    if (to_output > io->out_size)
      to_output = io->out_size;

    int blk_offset = blk? (ctx->offset - block_start(ctx, ctx->offset)) : 0;
    int out_offset = blk? ctx->output_curr : 0;
    size_t out = blk? (size_t)ctx->buf : (size_t)ctx->buf + ctx->output_curr;
    int out_type = 0;

    //if decrypt
    if (decrypt) {
      DVR_CryptoParams_t crypto_params;

      memset(&crypto_params, 0, sizeof(crypto_params));
      crypto_params.type = DVR_CRYPTO_TYPE_DECRYPT;
      memcpy(crypto_params.location, ctx->seg_location, strlen(ctx->seg_location));

      crypto_params.segment_id = ctx->seg;
      crypto_params.offset = blk? block_start(ctx, ctx->offset) : ctx->offset;

      dvr_io_t dec_io = {
        .in = out,
        .in_size = blk? ctx->block_size : ctx->read_curr - ctx->output_curr,
        .in_type = 0,

        //set the out, maybe the decryptor want an output area
        .out = io->out,
        .out_size = io->out_size,
        .out_type = io->out_type,
      };

      //decrypt
      int ret = decrypt(ctx->playback, &dec_io, &crypto_params);

      if (ret < 0) {
        log_inf("fffb_read: decrypt fail, ret:%d, lost:%#x", ret, to_output);
        ctx->output += to_output;
        return 0;
      }

      out = dec_io.out;
      out_type = dec_io.out_type;
    }

    log_inf("fffb_read: xxx fffbbuf:%p, decbuf:%#x, blk_off:%#x, out_off:%#x, output:%#x, output_curr:%#x, to_output:%#x",
        ctx->buf, out, blk_offset, out_offset, ctx->output, ctx->output_curr, to_output);

    if (out_type == 0)
      memcpy((void *)io->out, (void *)(out + blk_offset + out_offset), to_output);
    else
      io->out = out + blk_offset + out_offset;

    io->out_size = to_output;
    io->out_type = out_type;

    ctx->output_curr += to_output;

    ctx->output += to_output;

    log_inf("fffb_read: output:%#x/%#x, read:%#x", io->out_size, ctx->output, ctx->read_size);

    return io->out_size;
  }

  return 0;
}

static int find_idx(dvr_indexer_seg_idxes_t *seg_idxes, uint32_t time, dvr_indexer_idxes_frag_t **frag)
{
  dvr_indexer_idxes_frag_t *pf = seg_idxes->frags;
  int last_i = -1;

  int i;
#if 0
  for (i = 0; i < seg_idxes->cnt; i++) {
    dvr_indexer_idx_t *idx = fis_find_idx(pf, time);
    if (idx->time <= time) {
      if (is_frame(idx))
          last_i = i;
    } else {
      break;
    }
  }
#else
  do {
    for (i = 0; i < pf->cnt; i++) {
      if (pf->idxes[i].time <= time) {
        if (is_frame(&pf->idxes[i])) {
          *frag = pf;
          last_i = i;
        }
      } else {
        goto end;
      }
    }
    pf = pf->next;
  } while (frag_iter_valid(seg_idxes->frags, pf));
#endif
end:
  return last_i;
}

/*ret: -1=miss, 0=pass, 1=hit, -2=EOF/BOF*/
int dvr_indexer_playback_fffb_step_unlock(dvr_indexer_fffb_ctx_t *ctx)
{
  int ret = 0;

  /*calc the next step*/
  int t_next = (time_get_clock() - ctx->t_start) * ctx->speed;

  /*load idxes from segment if required(idxes miss)*/
  ret = update_idxes(ctx);
  if (ret < 0)
    return ret;

  ret = step_idx(ctx, t_next, (abs(t_next/1000) > abs((int)ctx->speed))? 1 : 0);

  if (ret == 1) {
    ctx->t_start = time_get_clock();
    ctx->anchor_start = ctx->anchor_step;
    ctx->anchor_last = ctx->anchor_step;

    init_read(ctx);
  }

  log_inf("fffb_step: %d %c%d, speed:%f, hit:%d",
      ctx->t_start, (t_next < 0)? ' ' : '+', t_next, ctx->speed, ret);

  return ret;
}

int dvr_indexer_playback_fffb_step(dvr_indexer_fffb_ctx_t *ctx)
{
  int ret = 0;
  pthread_mutex_lock(&ctx->lock);
  ret = dvr_indexer_playback_fffb_step_unlock(ctx);
  pthread_mutex_unlock(&ctx->lock);
  return ret;
}

int dvr_indexer_playback_fffb_read(dvr_indexer_fffb_ctx_t *ctx, dvr_io_t *io, int blk,
    int (*decrypt)(void *playback, dvr_io_t *, DVR_CryptoParams_t *), int *more)
{
  int ret = 0;

  pthread_mutex_lock(&ctx->lock);

  log_inf("fffb_read: size(step/read/output):%#x/%#x/%#x, astep:%d/%d, asize:%d/%d",
      ctx->step_size, ctx->read_size, ctx->output,
      ctx->anchor_step.segi, ctx->anchor_step.pos,
      ctx->anchor_size.segi, ctx->anchor_size.pos);

  if (ctx->step_size && anchor_valid(&ctx->anchor_step)) {

    if (ctx->read_size > ctx->output) {
      //check output those read
      ret = fffb_step_output(ctx, io, blk, decrypt);

    } else if (ctx->step_size > ctx->read_size) {
      //read all should read
      ret = fffb_step_read(ctx, blk);
      if (ret > 0)
        ret = fffb_step_output(ctx, io, blk, decrypt);
    }

    if (more)
      *more = (ctx->step_size > ctx->read_size
                || ctx->read_size > ctx->output)? 1 : 0;
  }

  pthread_mutex_unlock(&ctx->lock);
  return ret;
}


int dvr_indexer_playback_fffb_start(dvr_indexer_fffb_ctx_t *ctx, uint64_t seg, int time)
{
  int ret = 0;

  pthread_mutex_lock(&ctx->lock);

  log_inf("fffb_start: seg:%#llx, time:%d (speed:%f)", seg, time, ctx->speed);

  if (!IS_FB(ctx->speed) && seg == 0 && time == 0) {
    log_inf("fffb_start: time round to 1000");
    time = 1000; //
  }

  load_idxes(&ctx->seg_idxes[0], seg, 0, ctx);

  if (!idxes_loaded(&ctx->seg_idxes[0])) {
    log_err("fffb_start: fail to load idxes");
    ret = -2;
    goto end;
  }

  /*init start time with sys clk*/
  ctx->t_start = time_get_clock();

  dvr_indexer_idxes_frag_t *frag = NULL;
  int i = find_idx(&ctx->seg_idxes[0], time, &frag);
  if (i < 0) {
    log_err("fffb_start: FATAL: not found idx");
    ret = -2;
    goto end;
  }

  set_anchor(&ctx->anchor_start, 0, frag, i);
  set_anchor(&ctx->anchor_last, 0, frag, i);
  reset_anchor(&ctx->anchor_step);
  reset_anchor(&ctx->anchor_size);

  ret = dvr_indexer_playback_fffb_step_unlock(ctx);

end:
  pthread_mutex_unlock(&ctx->lock);
  return ret;
}

void dvr_indexer_playback_fffb_stop(dvr_indexer_fffb_ctx_t *ctx)
{
  pthread_mutex_lock(&ctx->lock);

  log_inf("fffb_stop");

  unload_idxes(&ctx->seg_idxes[0]);
  unload_idxes(&ctx->seg_idxes[1]);

  free(ctx->buf);

#ifndef offsetof
#define offsetof(TYPE, MEMBER) ((size_t) &((TYPE *)0)->MEMBER)
#endif
  memset((char *)ctx + offsetof(dvr_indexer_fffb_ctx_t, pad),
      0,
      sizeof(dvr_indexer_fffb_ctx_t) - offsetof(dvr_indexer_fffb_ctx_t, pad));

  reset_anchor(&ctx->anchor_start);
  reset_anchor(&ctx->anchor_last);
  reset_anchor(&ctx->anchor_step);
  reset_anchor(&ctx->anchor_size);

  ctx->last_speed = _INVALID_SPEED;

  pthread_mutex_unlock(&ctx->lock);
}


