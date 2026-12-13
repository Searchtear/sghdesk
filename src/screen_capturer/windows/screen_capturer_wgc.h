#ifndef _SCREEN_CAPTURER_WGC_H_
#define _SCREEN_CAPTURER_WGC_H_

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "screen_capturer.h"
#include "sgh_gpu_capture.h"

namespace crossdesk {

class ScreenCapturerWgc : public ScreenCapturer {
 public:
  ScreenCapturerWgc();
  ~ScreenCapturerWgc();

 public:
  bool IsWgcSupported();

  int Init(const int fps, cb_desktop_data cb) override;
  int Destroy() override;
  int Start(bool show_cursor) override;
  int Stop() override;

  int Pause(int monitor_index) override;
  int Resume(int monitor_index) override;

  std::vector<DisplayInfo> GetDisplayInfoList() { return display_info_list_; }

  int SwitchTo(int monitor_index);

 protected:
  void CleanUp();

 private:
  int StartCapture(int monitor_index, bool show_cursor);
  void StopCapture(int monitor_index);

  HMONITOR monitor_;
  MONITORINFOEX monitor_info_;
  std::vector<DisplayInfo> display_info_list_;
  int monitor_index_ = 0;

  // One GPU capture pipeline per monitor: WGC keeps the frame on the GPU and
  // the video processor converts it to NV12, so no BGRA buffer ever reaches
  // the CPU (upstream converted every frame with libyuv).
  std::vector<std::unique_ptr<sgh::GpuDesktopCapture>> captures_;
  std::vector<bool> running_flags_;

  std::atomic_bool running_;
  std::atomic_bool inited_;

  int fps_ = 60;
  bool show_cursor_ = true;

  cb_desktop_data on_data_ = nullptr;

  std::mutex frame_mutex_;
};
}  // namespace crossdesk
#endif
