/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#pragma once

/*
 * The video decoders behind voice_video.c, one interface: H.264 (tinyh264)
 * and, with CONFIG_VOICE_VIDEO_VP8, VP8 (libvpx_vp8). A decoder
 * reports the rows of its picture that are final as it decodes them, so the
 * panel can start before the frame is done.
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A decoded 4:2:0 picture: three planes with their own strides. w and h are
 * the decoder's (macroblock-aligned) size. */
typedef struct {
    const uint8_t *y, *u, *v;
    int y_stride, c_stride;
    int w, h;
} voice_pic_t;

typedef struct voice_vdec voice_vdec_t;

/* pic: the picture so far; rows: its luma rows that are final. */
typedef void (*voice_vdec_progress_t)(void *ctx, const voice_pic_t *pic, int rows);

/* codec: VOICE_VIDEO_CODEC_H264 or VOICE_VIDEO_CODEC_VP8 (voice_vstream.h). NULL: no memory
 * or a codec this build doesn't have. */
/* A decoder for codec whose pictures are at most max_w x max_h (the
 * stream's negotiated size): a stream that describes a larger one is an
 * error, before anything is allocated for it. */
voice_vdec_t *voice_vdec_open(uint8_t codec, int max_w, int max_h);
/* True if the access unit may make the decoder reallocate its pictures (an
 * H.264 parameter set or IDR slice, with or without a start code before it;
 * a VP8 keyframe): pictures it handed out before may be freed by
 * voice_vdec_decode, so wait for their readers first. */
bool voice_vdec_may_realloc(const voice_vdec_t *d, const uint8_t *buf, uint32_t len);
/* Optional H.264 reference-frame limit; no effect on VP8. Set before decode. */
void voice_vdec_limit_refs(voice_vdec_t *d, unsigned max_refs);
void voice_vdec_close(voice_vdec_t *d);
bool voice_vdec_has(uint8_t codec);
void voice_vdec_set_progress(voice_vdec_t *d, voice_vdec_progress_t cb, void *ctx);

typedef enum {
    VOICE_VDEC_PICTURE = 1,     /* *pic holds a picture to show */
    VOICE_VDEC_NO_PICTURE = 0,  /* decoded, nothing to show (parameter sets, a hidden frame) */
    VOICE_VDEC_ERROR = -1,      /* not decodable: wait for a keyframe */
} voice_vdec_result_t;

/* One frame: an H.264 access unit or a VP8 frame. The picture stays valid
 * until the decode after next (the decoder predicts the next frame from it). */
voice_vdec_result_t voice_vdec_decode(voice_vdec_t *d, const uint8_t *buf, uint32_t len, voice_pic_t *pic);

#ifdef __cplusplus
}
#endif
