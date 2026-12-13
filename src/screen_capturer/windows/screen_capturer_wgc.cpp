#include "screen_capturer_wgc.h"

#include <Windows.h>
#include <winrt/Windows.Foundation.Metadata.h>

#include <algorithm>
#include <cctype>

#include "rd_log.h"

namespace crossdesk {

static std::vector<DisplayInfo> gs_display_list;

std::string WideToUtf8(const std::wstring& wstr) {
  if (wstr.empty()) return {};
  int size_needed = WideCharToMultiByte(
      CP_UTF8, 0, wstr.data(), (int)wstr.size(), nullptr, 0, nullptr, nullptr);
  std::string result(size_needed, 0);
  WideCharToMultiByte(CP_UTF8, 0, wstr.data(), (int)wstr.size(), result.data(),
                      size_needed, nullptr, nullptr);
  return result;
}

std::string CleanDisplayName(const std::wstring& wide_name) {
  std::string name = WideToUtf8(wide_name);
  name.erase(std::remove_if(name.begin(), name.end(),
                            [](unsigned char c) { return !std::isalnum(c); }),
             name.end());
  return name;
}

BOOL WINAPI EnumMonitorProc(HMONITOR hmonitor, [[maybe_unused]] HDC hdc,
                            [[maybe_unused]] LPRECT lprc, LPARAM data) {
  MONITORINFOEX monitor_info_;
  monitor_info_.cbSize = sizeof(MONITORINFOEX);

  if (GetMonitorInfo(hmonitor, &monitor_info_)) {
    std::string display_name = CleanDisplayName(monitor_info_.szDevice);
    if (monitor_info_.dwFlags & MONITORINFOF_PRIMARY) {
      gs_display_list.insert(
          gs_display_list.begin(),
          {(void*)hmonitor, display_name,
           (monitor_info_.dwFlags & MONITORINFOF_PRIMARY) ? true : false,
           monitor_info_.rcMonitor.left, monitor_info_.rcMonitor.top,
           monitor_info_.rcMonitor.right, monitor_info_.rcMonitor.bottom});
      *(HMONITOR*)data = hmonitor;
    } else {
      gs_display_list.push_back(DisplayInfo(
          (void*)hmonitor, display_name,
          (monitor_info_.dwFlags & MONITORINFOF_PRIMARY) ? true : false,
          monitor_info_.rcMonitor.left, monitor_info_.rcMonitor.top,
          monitor_info_.rcMonitor.right, monitor_info_.rcMonitor.bottom));
    }
  }

  return true;
}

HMONITOR GetPrimaryMonitor() {
  HMONITOR hmonitor = nullptr;

  gs_display_list.clear();
  ::EnumDisplayMonitors(NULL, NULL, EnumMonitorProc, (LPARAM)&hmonitor);

  return hmonitor;
}

ScreenCapturerWgc::ScreenCapturerWgc() : monitor_(nullptr) {}

ScreenCapturerWgc::~ScreenCapturerWgc() {
  Stop();
  CleanUp();
}

bool ScreenCapturerWgc::IsWgcSupported() {
  try {
    /* no contract for IGraphicsCaptureItemInterop, verify 10.0.18362.0 */
    return winrt::Windows::Foundation::Metadata::ApiInformation::
        IsApiContractPresent(L"Windows.Foundation.UniversalApiContract", 8);
  } catch (const winrt::hresult_error&) {
    return false;
  } catch (...) {
    return false;
  }
}

int ScreenCapturerWgc::Init(const int fps, cb_desktop_data cb) {
  if (inited_ == true) return 0;

  fps_ = fps > 0 ? fps : 60;
  on_data_ = cb;

  if (!IsWgcSupported()) {
    LOG_ERROR("WGC not supported");
    return 2;
  }

  monitor_ = GetPrimaryMonitor();
  display_info_list_ = gs_display_list;

  if (display_info_list_.empty()) {
    LOG_ERROR("No display found");
    return -1;
  }

  captures_.clear();
  running_flags_.clear();
  for (int i = 0; i < static_cast<int>(display_info_list_.size()); i++) {
    const auto& display = display_info_list_[i];
    LOG_INFO(
        "index: {}, display name: {}, is primary: {}, bounds: ({}, {}) - "
        "({}, {})",
        i, display.name, (display.is_primary ? "yes" : "no"), display.left,
        display.top, display.right, display.bottom);
    captures_.push_back(std::make_unique<sgh::GpuDesktopCapture>());
    running_flags_.push_back(false);
  }

  inited_ = true;
  LOG_INFO("Default on monitor {}:{}", monitor_index_,
           display_info_list_[monitor_index_].name);
  return 0;
}

int ScreenCapturerWgc::Destroy() { return 0; }

int ScreenCapturerWgc::StartCapture(int monitor_index, bool show_cursor) {
  if (monitor_index < 0 ||
      monitor_index >= static_cast<int>(display_info_list_.size())) {
    return -1;
  }
  auto& capture = captures_[monitor_index];
  if (!capture) return -1;

  const std::string display_name = display_info_list_[monitor_index_].name;
  // Native resolution: the encoder receives exactly what the desktop shows.
  const int rc = capture->Start(
      (HMONITOR)display_info_list_[monitor_index].handle, fps_, 0, 0,
      show_cursor,
      [this, monitor_index](const sgh::CaptureFrame& frame) {
        if (!running_ || !on_data_) return;
        std::lock_guard<std::mutex> lock(frame_mutex_);
        on_data_(const_cast<unsigned char*>(frame.nv12),
                 static_cast<int>(frame.nv12_size), frame.width, frame.height,
                 display_info_list_[monitor_index].name.c_str());
      });
  if (rc != 0) {
    LOG_ERROR("GPU capture start failed on monitor {} rc={}", monitor_index, rc);
    return rc;
  }
  running_flags_[monitor_index] = true;
  LOG_INFO("Capturing monitor {} ({}) at {} fps, gpu_path={}", monitor_index,
           display_name, fps_, capture->gpu_path_active() ? 1 : 0);
  return 0;
}

void ScreenCapturerWgc::StopCapture(int monitor_index) {
  if (monitor_index < 0 ||
      monitor_index >= static_cast<int>(captures_.size())) {
    return;
  }
  if (captures_[monitor_index]) {
    captures_[monitor_index]->Stop();
  }
  running_flags_[monitor_index] = false;
}

int ScreenCapturerWgc::Start(bool show_cursor) {
  if (running_ == true) {
    LOG_ERROR("Screen capturer already running");
    return 0;
  }
  if (inited_ == false) {
    LOG_ERROR("Screen capturer not inited");
    return 4;
  }

  show_cursor_ = show_cursor;
  running_ = true;

  // Only the selected monitor streams; the others are started on demand by
  // SwitchTo so we never encode a second desktop in the background.
  const int rc = StartCapture(monitor_index_, show_cursor);
  if (rc != 0) {
    running_ = false;
    return rc;
  }
  return 0;
}

int ScreenCapturerWgc::Pause(int monitor_index) {
  if (monitor_index < 0 ||
      monitor_index >= static_cast<int>(captures_.size())) {
    LOG_ERROR("Invalid session index: {}", monitor_index);
    return -1;
  }
  if (running_flags_[monitor_index]) {
    StopCapture(monitor_index);
    LOG_INFO("Pausing session {}", monitor_index);
  }
  return 0;
}

int ScreenCapturerWgc::Resume(int monitor_index) {
  if (monitor_index < 0 ||
      monitor_index >= static_cast<int>(captures_.size())) {
    LOG_ERROR("Invalid session index: {}", monitor_index);
    return -1;
  }
  if (!running_flags_[monitor_index]) {
    const int rc = StartCapture(monitor_index, show_cursor_);
    if (rc != 0) return rc;
    LOG_INFO("Resuming session {}", monitor_index);
  }
  return 0;
}

int ScreenCapturerWgc::Stop() {
  running_ = false;

  for (int i = 0; i < static_cast<int>(captures_.size()); i++) {
    if (running_flags_[i]) {
      StopCapture(i);
    }
  }

  return 0;
}

int ScreenCapturerWgc::SwitchTo(int monitor_index) {
  if (monitor_index_ == monitor_index) {
    LOG_INFO("Already on monitor {}:{}", monitor_index_ + 1,
             display_info_list_[monitor_index_].name);
    return 0;
  }

  if (monitor_index >= static_cast<int>(display_info_list_.size())) {
    LOG_ERROR("Invalid monitor index: {}", monitor_index);
    return -1;
  }

  Pause(monitor_index_);

  monitor_index_ = monitor_index;
  LOG_INFO("Switching to monitor {}:{}", monitor_index_,
           display_info_list_[monitor_index_].name);

  Resume(monitor_index);

  return 0;
}

void ScreenCapturerWgc::CleanUp() {
  if (inited_) {
    for (auto& capture : captures_) {
      if (capture) capture->Stop();
    }
    captures_.clear();
    running_flags_.clear();
    inited_ = false;
  }
}
}  // namespace crossdesk
