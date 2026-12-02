// Minimal FFmpeg surface for deterministic first-frame allocation failure.
#pragma once
#include <stddef.h>
#include <stdint.h>
#define AV_CODEC_ID_AAC 1
#define AV_INPUT_BUFFER_PADDING_SIZE 64
#define AV_SAMPLE_FMT_FLTP 8
typedef struct AVCodec { int unused; } AVCodec;
typedef struct AVChannelLayout { int channels; } AVChannelLayout;
typedef struct AVCodecContext {
    uint8_t* extradata; int extradata_size, sample_rate; AVChannelLayout ch_layout;
} AVCodecContext;
typedef struct AVPacket { uint8_t* data; int size; } AVPacket;
typedef struct AVFrame { int format, nb_samples; uint8_t* data[8]; } AVFrame;
const AVCodec* avcodec_find_decoder(int);
AVCodecContext* avcodec_alloc_context3(const AVCodec*);
void avcodec_free_context(AVCodecContext**);
AVPacket* av_packet_alloc(void);
AVFrame* av_frame_alloc(void);
void av_packet_free(AVPacket**);
void av_frame_free(AVFrame**);
int avcodec_open2(AVCodecContext*, const AVCodec*, void*);
int avcodec_send_packet(AVCodecContext*, const AVPacket*);
int avcodec_receive_frame(AVCodecContext*, AVFrame*);
