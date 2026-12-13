#include "sgh_wmf_video_encoder.h"

#include "log.h"
#include "sgh_wmf_h264_encoder.h"

namespace minirtc {

struct SghWmfVideoEncoder::HardwareEncoder {
  sgh::WmfH264Encoder encoder;
};

SghWmfVideoEncoder::SghWmfVideoEncoder(std::shared_ptr<SystemClock> clock)
    : clock_(clock) {}

SghWmfVideoEncoder::~SghWmfVideoEncoder() {
  if (encoder_) encoder_->encoder.Shutdown();
}

std::string SghWmfVideoEncoder::GetEncoderName() const {
  if (encoder_) return encoder_->encoder.name();
  return "WMF hardware H.264";
}

int SghWmfVideoEncoder::Init(const MediaCodecConfig& config) {
  config_ = config;
  target_bitrate_ = config.init_bitrate > 0 ? config.init_bitrate
                                            : config_.average_bitrate;
  return 0;
}

int SghWmfVideoEncoder::Encode(
    const RawFrame& raw_frame,
    std::function<int(const EncodedFrame& encoded_frame)> on_encoded_image) {
  if (!raw_frame.Buffer()) return -1;

  // NV12 needs even dimensions, and the desktop capture already guarantees it.
  const int width = static_cast<int>(raw_frame.Width()) & ~1;
  const int height = static_cast<int>(raw_frame.Height()) & ~1;
  if (width < 64 || height < 64) return -1;

  if (!initialized_ || width != frame_width_ || height != frame_height_) {
    sgh::WmfEncoderConfig hw_config;
    hw_config.width = width;
    hw_config.height = height;
    hw_config.fps = config_.max_frame_rate > 0 ? config_.max_frame_rate : 60;
    // Screen content needs roughly 0.08-0.1 bits per pixel per second to keep
    // text crisp. This floor only prevents a cold-start estimate from encoding
    // at an unusable bitrate; the congestion controller still drives the value
    // through SetTargetBitrate.
    const int bpp_floor = static_cast<int>(
        static_cast<int64_t>(width) * height * hw_config.fps / 12);
    hw_config.bitrate_bps = target_bitrate_ > 0 ? target_bitrate_ : bpp_floor;
    if (hw_config.bitrate_bps < bpp_floor) hw_config.bitrate_bps = bpp_floor;
    hw_config.max_bitrate_bps = hw_config.bitrate_bps * 2;
    hw_config.gop = 9000;

    if (!encoder_) {
      encoder_ = std::make_unique<HardwareEncoder>();
    }
    encoder_->encoder.Shutdown();
    const int rc = encoder_->encoder.Init(hw_config);
    if (rc != 0) {
      LOG_ERROR("SGHdesk hardware encoder init failed ({})", rc);
      return -1;
    }
    LOG_INFO("SGHdesk hardware encoder: {} {}x{} {} kbps", GetEncoderName(),
             width, height, hw_config.bitrate_bps / 1000);
    frame_width_ = width;
    frame_height_ = height;
    initialized_ = true;
    force_idr_ = true;
  }

  const bool keyframe = force_idr_;
  force_idr_ = false;

  const uint64_t captured_timestamp = static_cast<uint64_t>(
      raw_frame.CapturedTimestamp() > 0 ? raw_frame.CapturedTimestamp()
                                        : clock_->CurrentTime());

  return encoder_->encoder.Encode(
      reinterpret_cast<const uint8_t*>(raw_frame.Buffer()), raw_frame.Size(),
      width, keyframe,
      [&](const uint8_t* data, size_t size, bool is_keyframe) {
        if (size == 0 || !on_encoded_image) return;
        EncodedFrame encoded_frame(data, size,
                                   static_cast<uint32_t>(frame_width_),
                                   static_cast<uint32_t>(frame_height_));
        encoded_frame.SetFrameType(is_keyframe ? VideoFrameType::kVideoFrameKey
                                               : VideoFrameType::kVideoFrameDelta);
        encoded_frame.SetEncodedWidth(static_cast<uint32_t>(frame_width_));
        encoded_frame.SetEncodedHeight(static_cast<uint32_t>(frame_height_));
        encoded_frame.SetCapturedTimestamp(static_cast<int64_t>(captured_timestamp));
        encoded_frame.SetEncodedTimestamp(clock_->CurrentTime());
        on_encoded_image(encoded_frame);
      });
}

int SghWmfVideoEncoder::ForceIdr() {
  force_idr_ = true;
  if (encoder_) return encoder_->encoder.ForceKeyFrame();
  return 0;
}

int SghWmfVideoEncoder::SetTargetBitrate(int bitrate) {
  if (bitrate <= 0) return -1;
  target_bitrate_ = bitrate;
  if (encoder_ && initialized_) {
    return encoder_->encoder.SetBitrate(bitrate);
  }
  return 0;
}

}  // namespace minirtc
