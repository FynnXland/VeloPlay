#include "media/Audio.hpp"

#include <algorithm>
#include <cstdlib>
#include <string>

#include <opus/opus.h>

namespace veloplay::media {

MicEncoder::MicEncoder() {
    int error = 0;
    OpusEncoder* encoder = opus_encoder_create(kMicSampleRate, kMicChannels, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &error);
    if (error != OPUS_OK || !encoder) return;
    // A constant rate that fills a packet exactly: with a variable rate quiet
    // blocks come out smaller, and the console drops those. The settings are
    // the ones chiaki-ng uses (lib/src/opusencoder.c).
    const opus_int32 bitrate = static_cast<opus_int32>(kMicPacketSize * 8 * kMicSampleRate / kMicFrameSamples);
    if (opus_encoder_ctl(encoder, OPUS_SET_BITRATE(bitrate)) != OPUS_OK || opus_encoder_ctl(encoder, OPUS_SET_VBR(0)) != OPUS_OK ||
        opus_encoder_ctl(encoder, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC)) != OPUS_OK ||
        opus_encoder_ctl(encoder, OPUS_SET_PHASE_INVERSION_DISABLED(1)) != OPUS_OK) {
        opus_encoder_destroy(encoder);
        return;
    }
    encoder_ = encoder;
}

MicEncoder::~MicEncoder() {
    if (encoder_) opus_encoder_destroy(static_cast<OpusEncoder*>(encoder_));
}

std::span<const std::uint8_t> MicEncoder::encode(std::span<const std::int16_t> interleaved) {
    if (!encoder_ || interleaved.size() != static_cast<std::size_t>(kMicFrameSamples * kMicChannels)) return {};
    const int written = opus_encode(static_cast<OpusEncoder*>(encoder_), interleaved.data(), kMicFrameSamples, packet_.data(),
                                    static_cast<opus_int32>(packet_.size()));
    if (written != static_cast<int>(packet_.size())) return {};
    return packet_;
}

namespace {
// The longest Opus packet holds 120 ms.
constexpr int kMaxPacketMs = 120;
constexpr std::uint32_t kHapticRumbleFloor = 100; // of 65535, as in chiaki-ng
} // namespace

Result<std::unique_ptr<AudioDecoder>> AudioDecoder::create(int sampleRate, int channels) {
    if (channels < 1 || channels > 2) {
        return Error{ErrorCode::InvalidArgument, "only mono and stereo audio are supported"};
    }
    int error = OPUS_OK;
    OpusDecoder* decoder = opus_decoder_create(sampleRate, channels, &error);
    if (!decoder || error != OPUS_OK) {
        return Error{ErrorCode::InvalidArgument, std::string("Opus decoder: ") + opus_strerror(error)};
    }
    std::unique_ptr<AudioDecoder> out(new AudioDecoder());
    out->decoder_ = decoder;
    out->channels_ = channels;
    out->pcm_.resize(static_cast<std::size_t>(sampleRate) * kMaxPacketMs / 1000 * static_cast<std::size_t>(channels));
    return out;
}

AudioDecoder::~AudioDecoder() {
    if (decoder_) opus_decoder_destroy(static_cast<OpusDecoder*>(decoder_));
}

Result<std::span<const std::int16_t>> AudioDecoder::decode(std::span<const std::uint8_t> packet) {
    if (packet.empty()) return Error{ErrorCode::InvalidData, "empty audio packet"};
    const int capacity = static_cast<int>(pcm_.size()) / channels_;
    const int frames = opus_decode(static_cast<OpusDecoder*>(decoder_), packet.data(),
                                   static_cast<opus_int32>(packet.size()), pcm_.data(), capacity, 0);
    if (frames < 0) return Error{ErrorCode::InvalidData, std::string("Opus: ") + opus_strerror(frames)};
    packetFrames_ = frames;
    return std::span<const std::int16_t>(pcm_.data(), static_cast<std::size_t>(frames * channels_));
}

Result<std::span<const std::int16_t>> AudioDecoder::conceal() {
    if (packetFrames_ <= 0) return Error{ErrorCode::InvalidData, "nothing heard yet to carry on"};
    const int frames = opus_decode(static_cast<OpusDecoder*>(decoder_), nullptr, 0, pcm_.data(), packetFrames_, 0);
    if (frames < 0) return Error{ErrorCode::InvalidData, std::string("Opus: ") + opus_strerror(frames)};
    return std::span<const std::int16_t>(pcm_.data(), static_cast<std::size_t>(frames * channels_));
}

AudioBuffer::AudioBuffer(int sampleRate, int channels, std::chrono::milliseconds target,
                         std::chrono::milliseconds limit)
    : sampleRate_(sampleRate),
      channels_(channels),
      targetFrames_(static_cast<std::size_t>(sampleRate) * static_cast<std::size_t>(target.count()) / 1000),
      limitFrames_(std::max(static_cast<std::size_t>(sampleRate) * static_cast<std::size_t>(limit.count()) / 1000,
                            targetFrames_ + 1)),
      lastOut_(static_cast<std::size_t>(channels), std::int16_t{0}) {}

void AudioBuffer::push(std::span<const std::int16_t> interleaved) {
    std::lock_guard lock(mutex_);
    // Make room at the front once the consumed part is the larger one.
    if (readIndex_ > 0 && readIndex_ * 2 >= samples_.size()) {
        samples_.erase(samples_.begin(), samples_.begin() + static_cast<std::ptrdiff_t>(readIndex_));
        readIndex_ = 0;
    }
    samples_.insert(samples_.end(), interleaved.begin(), interleaved.end());

    const std::size_t channels = static_cast<std::size_t>(channels_);
    const std::size_t frames = (samples_.size() - readIndex_) / channels;
    if (frames > limitFrames_) {
        const std::size_t drop = frames - targetFrames_;
        readIndex_ += drop * channels;
        dropped_ += drop;
    }
}

void AudioBuffer::setTarget(std::chrono::milliseconds target, std::chrono::milliseconds limit) {
    std::lock_guard lock(mutex_);
    targetFrames_ = static_cast<std::size_t>(sampleRate_) * static_cast<std::size_t>(std::max<std::int64_t>(target.count(), 0)) / 1000;
    limitFrames_ = std::max(static_cast<std::size_t>(sampleRate_) * static_cast<std::size_t>(std::max<std::int64_t>(limit.count(), 0)) / 1000,
                            targetFrames_ + 1);
}

std::uint64_t AudioBuffer::nudgedFrames() const {
    std::lock_guard lock(mutex_);
    return nudged_;
}

std::size_t AudioBuffer::pop(std::span<std::int16_t> out) {
    std::lock_guard lock(mutex_);
    const std::size_t channels = static_cast<std::size_t>(channels_);
    const std::size_t wanted = out.size() / channels;
    const std::size_t available = (samples_.size() - readIndex_) / channels;

    const std::size_t fadeFrames = static_cast<std::size_t>(sampleRate_) / 200; // 5 ms
    const auto silenceFrom = [&](std::size_t frame) {
        for (; frame < wanted; ++frame) {
            for (std::size_t c = 0; c < channels; ++c) {
                out[frame * channels + c] = static_cast<std::int16_t>(
                    static_cast<std::int64_t>(lastOut_[c]) * static_cast<std::int64_t>(fadeOutLeft_) /
                    static_cast<std::int64_t>(fadeFrames + 1));
            }
            if (fadeOutLeft_ > 0) --fadeOutLeft_;
        }
    };

    if (filling_) {
        // After a gap half the reserve is enough to go on; waiting for all of it made the gap longer
        // than the link did. A small reserve (haptics) is waited for in full.
        const std::size_t small = static_cast<std::size_t>(sampleRate_) / 50; // 20 ms
        const std::size_t enough = underruns_ == 0 ? targetFrames_ : std::max(targetFrames_ / 2, std::min(targetFrames_, small));
        if (available < enough || available == 0) {
            silenceFrom(0);
            return 0;
        }
        filling_ = false;
        fadeInLeft_ = underruns_ == 0 ? 0 : fadeFrames;
        level_ = static_cast<double>(available);
    }

    // Steer towards the target: more than 6 ms off, on average over a few blocks,
    // and one frame in kNudgeEvery is left out (too much waiting) or played twice (too little).
    level_ = level_ * 0.9 + static_cast<double>(available) * 0.1;
    const double tolerance = static_cast<double>(sampleRate_) * 0.006;
    const int steer = level_ > static_cast<double>(targetFrames_) + tolerance   ? 1
                      : level_ < static_cast<double>(targetFrames_) - tolerance ? -1
                                                                                : 0;
    const bool farBelow = level_ < static_cast<double>(targetFrames_) - static_cast<double>(sampleRate_) * 0.020;
    const std::size_t nudgeEvery = farBelow ? kNudgeEveryFarBelow : kNudgeEvery;
    const std::size_t end = samples_.size() / channels;
    std::size_t from = readIndex_ / channels;
    std::size_t real = 0;
    while (real < wanted && from < end) {
        std::copy_n(samples_.begin() + static_cast<std::ptrdiff_t>(from * channels), channels,
                    out.begin() + static_cast<std::ptrdiff_t>(real * channels));
        if (fadeInLeft_ > 0) {
            for (std::size_t c = 0; c < channels; ++c) {
                std::int16_t& sample = out[real * channels + c];
                sample = static_cast<std::int16_t>(static_cast<std::int64_t>(sample) *
                                                   static_cast<std::int64_t>(fadeFrames - fadeInLeft_) /
                                                   static_cast<std::int64_t>(fadeFrames));
            }
            --fadeInLeft_;
        }
        ++real;
        std::size_t step = 1;
        if (steer != 0 && ++nudgeCounter_ >= nudgeEvery) {
            nudgeCounter_ = 0;
            if (steer > 0 && from + 2 < end) step = 2;    // one frame left out
            else if (steer < 0) step = 0;                 // this frame again
            if (step != 1) ++nudged_;
        }
        from += step;
    }
    if (real > 0) {
        std::copy_n(out.begin() + static_cast<std::ptrdiff_t>((real - 1) * channels), channels, lastOut_.begin());
    }
    readIndex_ = from * channels;
    if (real < wanted) {
        ++underruns_;
        filling_ = true;
        fadeOutLeft_ = fadeFrames;
        silenceFrom(real);
    }
    return real;
}

std::chrono::milliseconds AudioBuffer::buffered() const {
    std::lock_guard lock(mutex_);
    const std::size_t frames = (samples_.size() - readIndex_) / static_cast<std::size_t>(channels_);
    return std::chrono::milliseconds(frames * 1000 / static_cast<std::size_t>(sampleRate_));
}

std::uint64_t AudioBuffer::underruns() const {
    std::lock_guard lock(mutex_);
    return underruns_;
}

std::uint64_t AudioBuffer::droppedFrames() const {
    std::lock_guard lock(mutex_);
    return dropped_;
}

std::span<const std::int16_t> HapticsUpsampler::convert(std::span<const std::int16_t> stereo) {
    constexpr int factor = kDualSenseAudioRate / kHapticsSampleRate; // 16
    const std::size_t frames = stereo.size() / 2;
    out_.assign(frames * static_cast<std::size_t>(factor) * kDualSenseAudioChannels, 0);
    std::size_t at = 0;
    for (std::size_t i = 0; i < frames; ++i) {
        const std::int16_t left = stereo[i * 2];
        const std::int16_t right = stereo[i * 2 + 1];
        // Straight lines between the samples. The actuators answer to a few
        // hundred hertz at most, far below anything this could distort.
        for (int step = 1; step <= factor; ++step) {
            out_[at + 2] = static_cast<std::int16_t>(lastLeft_ + (left - lastLeft_) * step / factor);
            out_[at + 3] = static_cast<std::int16_t>(lastRight_ + (right - lastRight_) * step / factor);
            at += kDualSenseAudioChannels;
        }
        lastLeft_ = left;
        lastRight_ = right;
    }
    return out_;
}

void HapticsUpsampler::reset() {
    lastLeft_ = 0;
    lastRight_ = 0;
}

RumbleLevel hapticsToRumble(std::span<const std::int16_t> stereo) {
    const std::size_t frames = stereo.size() / 2;
    if (frames == 0) return {};
    std::uint64_t sumLeft = 0;
    std::uint64_t sumRight = 0;
    for (std::size_t i = 0; i < frames; ++i) {
        sumLeft += static_cast<std::uint64_t>(std::abs(static_cast<int>(stereo[i * 2])));
        sumRight += static_cast<std::uint64_t>(std::abs(static_cast<int>(stereo[i * 2 + 1])));
    }
    const auto level = [&](std::uint64_t sum) -> std::uint8_t {
        const std::uint64_t strength = std::min<std::uint64_t>(sum * 2 / frames, 65535);
        if (strength <= kHapticRumbleFloor) return 0;
        return static_cast<std::uint8_t>(std::max<std::uint64_t>(strength >> 8, 1));
    };
    return {level(sumLeft), level(sumRight)};
}


bool SoundReserve::update(std::uint64_t underruns, Clock::time_point now) {
    if (!known_ || underruns < seen_) {
        // The first count of a stream, or a new device that counts from zero: a starting point only.
        known_ = true;
        seen_ = underruns;
        if (since_ == Clock::time_point{}) since_ = now;
        return false;
    }
    if (underruns > seen_) {
        seen_ = underruns;
        since_ = now;
        const auto raised = std::min(kHighest, reserve_ + kRaise);
        if (raised == reserve_) return false;
        reserve_ = raised;
        return true;
    }
    if (now - since_ >= kCalm && reserve_ > kLowest) {
        since_ = now;
        reserve_ = std::max(kLowest, reserve_ - kLower);
        return true;
    }
    return false;
}

void SoundReserve::restart(Clock::time_point now) {
    known_ = false;
    seen_ = 0;
    since_ = now;
}

} // namespace veloplay::media
