/*
 * SGHdesk pipeline probe.
 *
 * Standalone verification of the SGHdesk high resolution pipeline on the
 * current machine: monitor capture -> GPU BGRA/NV12 conversion -> hardware
 * H.264 encode -> elementary stream file. It links only against the Windows
 * SDK, so it can be built and run without the full desktop application.
 *
 * Usage: sgh_probe.exe [seconds] [fps] [output.h264]
 */

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#include <winrt/Windows.Foundation.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "../../submodules/minirtc/src/sgh/sgh_gpu_capture.h"
#include "../../submodules/minirtc/src/sgh/sgh_wmf_h264_encoder.h"

namespace {

double NowSeconds() {
  using namespace std::chrono;
  return duration_cast<duration<double>>(steady_clock::now().time_since_epoch())
      .count();
}

}  // namespace

int main(int argc, char** argv) {
  winrt::init_apartment(winrt::apartment_type::multi_threaded);

  const int seconds = argc > 1 ? std::atoi(argv[1]) : 5;
  const int fps = argc > 2 ? std::atoi(argv[2]) : 60;
  std::string path = argc > 3 ? argv[3] : "sgh_capture.h264";

  auto monitors = sgh::EnumMonitors();
  if (monitors.empty()) {
    std::printf("[probe] no monitor found\n");
    return 1;
  }
  const auto& monitor = monitors.front();
  std::printf("[probe] monitor=%s %dx%d primary=%d\n", monitor.name.c_str(),
              monitor.right - monitor.left, monitor.bottom - monitor.top,
              monitor.primary ? 1 : 0);

  sgh::WmfH264Encoder encoder;
  sgh::WmfEncoderConfig encoder_config;
  encoder_config.fps = fps;
  encoder_config.width = 1920;
  encoder_config.height = 1080;
  // Reconfigured with the real capture size on the first frame.

  FILE* out = nullptr;
  fopen_s(&out, path.c_str(), "wb");
  if (!out) {
    std::printf("[probe] cannot open %s\n", path.c_str());
    return 1;
  }

  uint64_t frames = 0;
  uint64_t window_frames = 0;
  uint64_t total_frames = 0;
  uint64_t bytes = 0;
  uint64_t keyframes = 0;
  int last_width = 0;
  int last_height = 0;
  int last_dirty = 0;
  int last_blocks = 0;
  bool encoder_ready = false;
  double window_start = 0.0;
  double capture_start = 0.0;

  sgh::GpuDesktopCapture capture;
  const int rc = capture.Start(
      monitor.handle, fps, 0, 0, true,
      [&](const sgh::CaptureFrame& frame) {
        if (!encoder_ready) {
          encoder_config.width = frame.width;
          encoder_config.height = frame.height;
          // ~0.083 bits per pixel per second, the same budget the encoder
          // adapter uses for screen content.
          encoder_config.bitrate_bps =
              static_cast<int>(static_cast<int64_t>(frame.width) * frame.height *
                               fps / 12);
          encoder_config.max_bitrate_bps = encoder_config.bitrate_bps * 2;
          const int init_rc = encoder.Init(encoder_config);
          std::printf("[probe] capture=%dx%d gpu_path=%d encoder=\"%s\" init=%d\n",
                      frame.width, frame.height,
                      capture.gpu_path_active() ? 1 : 0, encoder.name().c_str(),
                      init_rc);
          if (init_rc != 0) {
            std::printf("[probe] hardware encoder unavailable\n");
            return;
          }
          encoder_ready = true;
          window_start = NowSeconds();
          capture_start = window_start;
        }

        last_width = frame.width;
        last_height = frame.height;
        last_dirty = frame.dirty_blocks;
        last_blocks = frame.total_blocks;

        const int encode_rc = encoder.Encode(
            frame.nv12, frame.nv12_size, frame.stride, total_frames == 0,
            [&](const uint8_t* data, size_t size, bool keyframe) {
              if (out) fwrite(data, 1, size, out);
              bytes += size;
              if (keyframe) ++keyframes;
            });
        if (encode_rc != 0) {
          std::printf("[probe] encode failed rc=%d\n", encode_rc);
          return;
        }
        ++frames;
        ++window_frames;
        ++total_frames;

        const double now = NowSeconds();
        if (now - window_start >= 1.0) {
          std::printf(
              "[probe] t=%.1fs fps=%.1f kbps=%.0f dirty=%d/%d res=%dx%d "
              "keyframes=%llu\n",
              now - capture_start, window_frames / (now - window_start),
              bytes * 8.0 / (now - window_start) / 1000.0, last_dirty,
              last_blocks, last_width, last_height,
              (unsigned long long)keyframes);
          window_start = now;
          window_frames = 0;
          bytes = 0;
        }
      });

  if (rc != 0) {
    std::printf("[probe] capture failed rc=%d\n", rc);
    if (out) fclose(out);
    return 2;
  }

  std::printf("[probe] capturing for %d seconds at %d fps...\n", seconds, fps);
  Sleep(static_cast<DWORD>(seconds) * 1000);
  std::printf(
      "[probe] arrived=%d delivered=%d last_error_step=%d hr=0x%08lX nv12=%d "
      "nv12_pool_hr=0x%08lX\n",
      capture.frames_arrived(), capture.frames_delivered(),
      capture.last_error_step(),
      static_cast<unsigned long>(capture.last_error_hr()),
      capture.nv12_source_active() ? 1 : 0,
      static_cast<unsigned long>(capture.nv12_pool_error()));
  capture.Stop();
  encoder.Shutdown();
  if (out) fclose(out);
  std::printf("[probe] wrote %s\n", path.c_str());
  return 0;
}
