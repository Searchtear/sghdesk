/*
 * SGHdesk high resolution desktop capture.
 *
 * The upstream CrossDesk capture path copies a BGRA frame from the GPU to the
 * CPU, converts it to NV12 with libyuv and only then hands it to the encoder.
 * At 2560x1440/3840x2160 that costs 4 bytes per pixel of PCIe traffic plus a
 * full CPU colour conversion per frame, so the capture rate collapses, the
 * adaptation logic sees a "slow" source and permanently downgrades the
 * resolution. That is the root cause of the soft picture.
 *
 * This module keeps the frame on the GPU: Windows.Graphics.Capture produces a
 * BGRA texture, an ID3D11VideoProcessor converts (and optionally downscales)
 * it to NV12, and exactly one NV12 staging read-back feeds the encoder. Pixel
 * traffic drops to 1.5 bytes per pixel and the CPU never touches RGB.
 *
 * It also reports a coarse damage map (32x32 blocks) so a static desktop can
 * skip redundant encodes without lowering the encoded frame rate of a busy
 * desktop.
 */

#ifndef _SGH_GPU_CAPTURE_H_
#define _SGH_GPU_CAPTURE_H_

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#include <d3d11.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace sgh {

struct CaptureFrame {
  // Packed NV12: Y plane (width * height) followed by interleaved UV plane
  // (width * height / 2). Valid only for the duration of the callback.
  const uint8_t* nv12 = nullptr;
  size_t nv12_size = 0;
  int width = 0;
  int height = 0;
  int stride = 0;
  // Damage statistics against the previously delivered frame.
  int dirty_blocks = 0;
  int total_blocks = 0;
  bool full_frame = true;
};

class GpuDesktopCapture {
 public:
  using FrameCallback = std::function<void(const CaptureFrame&)>;

  GpuDesktopCapture();
  ~GpuDesktopCapture();

  // target_width/height of 0 keeps the monitor resolution. A smaller target is
  // produced by the GPU video processor, never on the CPU.
  int Start(HMONITOR monitor, int target_fps, int target_width,
            int target_height, bool show_cursor, FrameCallback on_frame);

  void Stop();

  bool running() const { return running_.load(); }
  int source_width() const { return source_width_.load(); }
  int source_height() const { return source_height_.load(); }
  int output_width() const { return out_width_.load(); }
  int output_height() const { return out_height_.load(); }
  // true when the GPU conversion path is active (no libyuv fallback needed).
  bool gpu_path_active() const { return gpu_path_active_.load(); }

  // Delivers a frame only when at least this share of blocks changed. 0
  // delivers every captured frame.
  void set_min_dirty_percent(int percent) { min_dirty_percent_ = percent; }

  void ForceKeyFrame() { force_full_frame_ = true; }

  // Diagnostics: frames handed over by Windows.Graphics.Capture and frames that
  // made it through the GPU conversion. last_error_step() names the stage that
  // failed (0 = none).
  int frames_arrived() const { return frames_arrived_.load(); }
  int frames_delivered() const { return frames_delivered_.load(); }
  int last_error_step() const { return last_error_step_.load(); }
  long last_error_hr() const { return last_error_hr_.load(); }
  // True when Windows.Graphics.Capture delivers NV12 and the GPU conversion is
  // skipped entirely.
  bool nv12_source_active() const { return nv12_source_.load(); }
  long nv12_pool_error() const { return nv12_pool_error_.load(); }

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  std::atomic<bool> running_{false};
  std::atomic<int> source_width_{0};
  std::atomic<int> source_height_{0};
  std::atomic<int> out_width_{0};
  std::atomic<int> out_height_{0};
  std::atomic<bool> gpu_path_active_{false};
  std::atomic<int> min_dirty_percent_{0};
  std::atomic<bool> force_full_frame_{true};
  std::atomic<int> frames_arrived_{0};
  std::atomic<int> frames_delivered_{0};
  std::atomic<int> last_error_step_{0};
  std::atomic<long> last_error_hr_{0};
  std::atomic<bool> nv12_source_{false};
  std::atomic<long> nv12_pool_error_{0};
};

// Enumerates monitors for the caller (primary first).
struct MonitorEntry {
  HMONITOR handle = nullptr;
  std::string name;
  bool primary = false;
  int left = 0, top = 0, right = 0, bottom = 0;
};
std::vector<MonitorEntry> EnumMonitors();

}  // namespace sgh

#endif  // _SGH_GPU_CAPTURE_H_
