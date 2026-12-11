#include "media/atrac_decoder.hpp"
#include "media/ffmpeg_raii.hpp"

#include <algorithm>
#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/samplefmt.h>
}

namespace mhf::psp::media {

struct AtracDecoder::Impl {
    AvCodecContextPtr context;
    AvPacketPtr packet;
    AvFramePtr frame;
};

AtracDecoder::AtracDecoder() : impl_(std::make_unique<Impl>()) {}
AtracDecoder::~AtracDecoder() = default;

bool AtracDecoder::is_open() const noexcept { return impl_->context != nullptr; }

bool AtracDecoder::open(unsigned channels, unsigned bytes_per_frame) {
    close();
    if (channels == 0 || channels > 2 || bytes_per_frame == 0) return false;
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_ATRAC3P);
    if (codec == nullptr) return false;
    impl_->context.reset(avcodec_alloc_context3(codec));
    impl_->packet.reset(av_packet_alloc());
    impl_->frame.reset(av_frame_alloc());
    if (!impl_->context || !impl_->packet || !impl_->frame) {
        close();
        return false;
    }
    impl_->context->sample_fmt = AV_SAMPLE_FMT_FLTP;
    // The PSMF header does not say the sample rate; the PSP sound library uses the same one for every movie.
    impl_->context->sample_rate = 44100;
    impl_->context->block_align = static_cast<int>(bytes_per_frame);
    av_channel_layout_default(&impl_->context->ch_layout, static_cast<int>(channels));
    if (avcodec_open2(impl_->context.get(), codec, nullptr) < 0) {
        close();
        return false;
    }
    channels_ = channels;
    return true;
}

void AtracDecoder::close() {
    impl_->context.reset();
    impl_->packet.reset();
    impl_->frame.reset();
}

bool AtracDecoder::decode(std::span<const std::uint8_t> frame, std::int16_t *out) noexcept {
    std::memset(out, 0, static_cast<std::size_t>(kAtracSamplesPerFrame) * channels_ * sizeof(std::int16_t));
    if (!impl_->context || frame.empty()) return false;
    AVPacket *packet = impl_->packet.get();
    AVFrame *decoded = impl_->frame.get();
    bool produced = false;
    if (av_new_packet(packet, static_cast<int>(frame.size())) >= 0) {
        std::memcpy(packet->data, frame.data(), frame.size());
        if (avcodec_send_packet(impl_->context.get(), packet) >= 0) {
            while (avcodec_receive_frame(impl_->context.get(), decoded) == 0) {
                if (decoded->format == AV_SAMPLE_FMT_FLTP && decoded->nb_samples > 0) {
                    const int count = std::min<int>(decoded->nb_samples, kAtracSamplesPerFrame);
                    const float *left = reinterpret_cast<const float *>(decoded->data[0]);
                    const float *right = channels_ == 2 ? reinterpret_cast<const float *>(decoded->data[1]) : left;
                    for (int i = 0; i < count; ++i) {
                        out[static_cast<std::size_t>(i) * channels_] = static_cast<std::int16_t>(
                            std::clamp(left[i], -1.0f, 1.0f) * 32767.0f);
                        if (channels_ == 2)
                            out[static_cast<std::size_t>(i) * 2u + 1u] = static_cast<std::int16_t>(
                                std::clamp(right[i], -1.0f, 1.0f) * 32767.0f);
                    }
                    produced = count > 0;
                }
                av_frame_unref(decoded);
                break; // one frame in, one frame out
            }
        }
        av_packet_unref(packet);
    }
    return produced;
}

} // namespace mhf::psp::media
