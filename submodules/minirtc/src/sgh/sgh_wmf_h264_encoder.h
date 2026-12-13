/*
 * SGHdesk hardware H.264 encoder (Windows Media Foundation).
 *
 * Upstream CrossDesk only reaches a hardware encoder on Windows when the build
 * enables USE_CUDA (NVENC). Everything else - including every Intel/AMD machine
 * - silently falls back to the software OpenH264 encoder, which cannot keep up
 * with a native 1440p/4K desktop and forces the adaptation logic to shrink the
 * picture. This class uses the Media Foundation hardware encoder MFT, so Intel
 * Quick Sync, NVIDIA NVENC and AMD VCE/AMF all go through one code path.
 *
 * Input is packed NV12 (stride == width) and output is an Annex-B H.264
 * elementary stream, which is exactly what the RTP packetizer expects.
 */

#ifndef _SGH_WMF_H264_ENCODER_H_
#define _SGH_WMF_H264_ENCODER_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace sgh {

struct WmfEncoderConfig {
  int width = 1920;
  int height = 1080;
  int fps = 60;
  int bitrate_bps = 12'000'000;
  int max_bitrate_bps = 20'000'000;
  // Long GOP: a desktop does not need periodic IDRs, and every IDR costs a
  // full frame of bits that a static screen would rather spend on detail.
  int gop = 9000;
  // 0..100, higher means better quality at the cost of encoder time.
  int quality_vs_speed = 100;
  bool low_latency = true;
};

using WmfPacketCallback =
    std::function<void(const uint8_t* data, size_t size, bool keyframe)>;

class WmfH264Encoder {
 public:
  WmfH264Encoder();
  ~WmfH264Encoder();

  WmfH264Encoder(const WmfH264Encoder&) = delete;
  WmfH264Encoder& operator=(const WmfH264Encoder&) = delete;

  // Returns 0 on success, negative when no hardware encoder is usable.
  int Init(const WmfEncoderConfig& config);

  // Cheap probe used by the encoder factory before committing to the hardware
  // path, so an Intel/AMD/NVIDIA machine never silently loses hardware encode.
  static bool HardwareEncoderAvailable();

  // Returns 0 when the frame was accepted. on_packet may be called zero or
  // more times; it runs on the calling thread.
  int Encode(const uint8_t* nv12, size_t size, int stride, bool force_keyframe,
             const WmfPacketCallback& on_packet);

  int SetBitrate(int bitrate_bps);
  int ForceKeyFrame();

  void Shutdown();

  bool hardware() const { return hardware_; }
  const std::string& name() const { return name_; }
  int width() const { return config_.width; }
  int height() const { return config_.height; }

 private:
  struct Impl;
  Impl* impl_ = nullptr;
  WmfEncoderConfig config_;
  bool hardware_ = false;
  std::string name_;
};

}  // namespace sgh

#endif  // _SGH_WMF_H264_ENCODER_H_
