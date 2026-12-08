#include "audio_encoder.h"

#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>

#include "log.h"

#define MAX_PACKET_SIZE 4000

namespace minirtc {

AudioEncoder::AudioEncoder(int sample_rate, int channel_num, int frame_size)
    : sample_rate_(sample_rate),
      channel_num_(channel_num),
      frame_size_(frame_size) {}

AudioEncoder::~AudioEncoder() {
  if (opus_encoder_) {
    opus_encoder_destroy(opus_encoder_);
    opus_encoder_ = nullptr;
  }
}

int AudioEncoder::Init(const MediaCodecConfig& config) {
  if (opus_encoder_) {
    opus_encoder_destroy(opus_encoder_);
    opus_encoder_ = nullptr;
  }
  int err;
  opus_encoder_ = opus_encoder_create(sample_rate_, channel_num_,
                                      OPUS_APPLICATION_AUDIO, &err);
  if (err != OPUS_OK || opus_encoder_ == nullptr) {
    LOG_ERROR("Create opus encoder failed: {}", opus_strerror(err));
    return -1;
  }

  const opus_int32 target_bitrate = channel_num_ >= 2 ? 128000 : 96000;
  if (opus_encoder_ctl(opus_encoder_, OPUS_SET_LSB_DEPTH(16)) != OPUS_OK ||
      opus_encoder_ctl(opus_encoder_, OPUS_SET_EXPERT_FRAME_DURATION(
                                          OPUS_FRAMESIZE_10_MS)) != OPUS_OK ||
      opus_encoder_ctl(opus_encoder_,
                       OPUS_SET_BANDWIDTH(OPUS_BANDWIDTH_FULLBAND)) !=
          OPUS_OK ||
      opus_encoder_ctl(opus_encoder_, OPUS_SET_BITRATE(target_bitrate)) !=
          OPUS_OK ||
      opus_encoder_ctl(opus_encoder_,
                       OPUS_SET_INBAND_FEC(config.audio_fec_enabled ? 1 : 0)) !=
          OPUS_OK ||
      opus_encoder_ctl(opus_encoder_, OPUS_SET_PACKET_LOSS_PERC(
                                          config.audio_fec_enabled ? 5 : 0)) !=
          OPUS_OK) {
    LOG_ERROR("Failed configuring Opus FEC / frame duration");
    opus_encoder_destroy(opus_encoder_);
    opus_encoder_ = nullptr;
    return -1;
  }

  return 0;
}

int AudioEncoder::Encode(
    const uint8_t* data, size_t size,
    EncodedAudioCallback on_encoded_audio_buffer) {
  if (!data || size == 0 || !on_encoded_audio_buffer) {
    return -1;
  }

  if (!opus_encoder_) {
    LOG_ERROR("Opus encoder not initialized");
    return -1;
  }

  const auto* pcm = reinterpret_cast<const opus_int16*>(data);
  const auto frame_bytes = static_cast<size_t>(frame_size_) * sizeof(opus_int16);
  std::array<opus_int16, 480 * 2> stereo;
  if (size == frame_bytes && channel_num_ == 2 && frame_size_ == 480) {
    // Mono API callers supply one sample per instant. Duplicate it into both channels.
    for (int i = 0; i < frame_size_; ++i) {
      stereo[2 * i] = stereo[2 * i + 1] = pcm[i];
    }
    pcm = stereo.data();
  } else if (size != frame_bytes * channel_num_) {
    LOG_ERROR("Invalid PCM frame size: {} bytes for {} channels", size, channel_num_);
    return -1;
  }

  // Local output buffer (thread-safe)
  unsigned char out_data[MAX_PACKET_SIZE] = {0};

  int ret = opus_encode(opus_encoder_, pcm, frame_size_, out_data, MAX_PACKET_SIZE);
  if (ret < 0) {
    LOG_ERROR("Opus encode failed: {}", opus_strerror(ret));
    return -1;
  }

  return on_encoded_audio_buffer(reinterpret_cast<char*>(out_data), ret,
                                 frame_size_);
}
}  // namespace minirtc
