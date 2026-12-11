#pragma once

// Stateless-deleter RAII owners for FFmpeg handles (AGENTS.md §3).

#include <memory>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/mem.h>
}

namespace mhf::psp::media {

struct AvCodecContextDeleter {
    void operator()(AVCodecContext *ctx) const noexcept { avcodec_free_context(&ctx); }
};
struct AvPacketDeleter {
    void operator()(AVPacket *pkt) const noexcept { av_packet_free(&pkt); }
};
struct AvFrameDeleter {
    void operator()(AVFrame *frm) const noexcept { av_frame_free(&frm); }
};
struct AvMemDeleter {
    void operator()(void *p) const noexcept { av_free(p); }
};

using AvCodecContextPtr = std::unique_ptr<AVCodecContext, AvCodecContextDeleter>;
using AvPacketPtr = std::unique_ptr<AVPacket, AvPacketDeleter>;
using AvFramePtr = std::unique_ptr<AVFrame, AvFrameDeleter>;
using AvMemPtr = std::unique_ptr<void, AvMemDeleter>;

} // namespace mhf::psp::media
