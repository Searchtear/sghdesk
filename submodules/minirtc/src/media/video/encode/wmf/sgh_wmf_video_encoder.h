/*
 * SGHdesk: adapts the Media Foundation hardware H.264 encoder to the MiniRTC
 * VideoEncoder interface so the desktop app gets Quick Sync / NVENC / AMF
 * encoding instead of the software OpenH264 fallback.
 */

#ifndef _SGH_WMF_VIDEO_ENCODER_H_
#define _SGH_WMF_VIDEO_ENCODER_H_

#include <memory>
#include <string>

#include "media_codec.h"
#include "video_encoder.h"

namespace minirtc {

class SghWmfVideoEncoder : public VideoEncoder {
 public:
  explicit SghWmfVideoEncoder(std::shared_ptr<SystemClock> clock);
  ~SghWmfVideoEncoder() override;

  int Init(const MediaCodecConfig& config) override;

  int Encode(const RawFrame& raw_frame,
             std::function<int(const EncodedFrame& encoded_frame)>
                 on_encoded_image) override;

  int ForceIdr() override;

  int SetTargetBitrate(int bitrate) override;

  int GetResolution(int* width, int* height) const override {
    if (!initialized_) return -1;
    *width = frame_width_;
    *height = frame_height_;
    return 0;
  }

  std::string GetEncoderName() const override;

 private:
  struct HardwareEncoder;
  std::unique_ptr<HardwareEncoder> encoder_;
  std::shared_ptr<SystemClock> clock_ = nullptr;
  MediaCodecConfig config_;
  int frame_width_ = 0;
  int frame_height_ = 0;
  int target_bitrate_ = 0;
  bool initialized_ = false;
  bool force_idr_ = true;
};

}  // namespace minirtc

#endif  // _SGH_WMF_VIDEO_ENCODER_H_
