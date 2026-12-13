#include "resolution_adapter.h"

#include <algorithm>

#include "libyuv.h"
#include "log.h"

namespace minirtc {
namespace {
// SGHdesk: never hand the encoder more pixels than the desktop really has.
// The upstream implementation derived the target from the tier aspect ratio
// alone, so a 1920x1080 screen could be encoded as 2560x1440 and a 1680x1050
// screen was padded up to 1920x1080.
void FitToSource(int src_width, int src_height, int* width, int* height) {
  int w = *width;
  int h = *height;
  if (w <= src_width && h <= src_height) return;

  const double scale = std::min(
      {1.0, static_cast<double>(src_width) / w, static_cast<double>(src_height) / h});
  w = static_cast<int>(w * scale) & ~1;
  h = static_cast<int>(h * scale) & ~1;
  w = std::min(w, src_width & ~1);
  h = std::min(h, src_height & ~1);
  *width = std::max(2, w);
  *height = std::max(2, h);
}
}  // namespace

ResolutionAdapter::ResolutionAdapter(VideoQuality video_quality)
    : video_quality_(video_quality) {}

ResolutionAdapter::~ResolutionAdapter() {}

int ResolutionAdapter::GetResolution(int target_bitrate, int current_width,
                                     int current_height, int* target_width,
                                     int* target_height) {
  if (!target_width || !target_height || current_width < 2 ||
      current_height < 2) {
    *target_width = -1;
    *target_height = -1;
    return -1;
  }

  const auto limits = GetBitrateLimits();
  if (limits.empty()) {
    *target_width = -1;
    *target_height = -1;
    return -1;
  }

  // Highest tier the link can sustain; below the first threshold stay at the
  // smallest tier instead of collapsing the picture further.
  const ResolutionBitrateLimits* chosen = &limits.front();
  for (const auto& tier : limits) {
    if (target_bitrate >= tier.min_bitrate_bps) chosen = &tier;
  }

  int width = chosen->width;
  int height = chosen->height;
  FitToSource(current_width, current_height, &width, &height);

  *target_width = width;
  *target_height = height;
  return 0;
}

int ResolutionAdapter::ResolutionDowngrade(const XVideoFrame* video_frame,
                                           int target_width, int target_height,
                                           XVideoFrame* scaled_frame) {
  if (target_width <= 0 || target_height <= 0) {
    return -1;
  }

  scaled_frame->width = target_width;
  scaled_frame->height = target_height;
  scaled_frame->size = target_width * target_height * 3 / 2;
  scaled_frame->data = new char[scaled_frame->size];

  libyuv::NV12Scale(
      (const uint8_t*)(video_frame->data), video_frame->width,
      (const uint8_t*)(video_frame->data +
                       video_frame->width * video_frame->height),
      video_frame->width, video_frame->width, video_frame->height,
      (uint8_t*)(scaled_frame->data), target_width,
      (uint8_t*)(scaled_frame->data + target_width * target_height),
      target_width, target_width, target_height, libyuv::kFilterLinear);

  return 0;
}

int ResolutionAdapter::ResolutionDowngrade(const RawFrame& video_frame,
                                           int target_width, int target_height,
                                           RawFrame& scaled_frame) {
  if (target_width <= 0 || target_height <= 0) {
    return -1;
  }

  int scaled_resolution = target_width * target_height * 3 / 2;
  if (scaled_resolution > tmp_buffer_.size()) {
    tmp_buffer_.resize(scaled_resolution);
  }

  const int src_width = video_frame.Width();
  const int src_height = video_frame.Height();
  const uint8_t* y_plane = video_frame.Buffer();
  const uint8_t* uv_plane = y_plane + src_width * src_height;

  uint8_t* dst_y = tmp_buffer_.data();
  uint8_t* dst_uv = dst_y + target_width * target_height;

  libyuv::NV12Scale(y_plane, src_width, uv_plane, src_width, src_width,
                    src_height, dst_y, target_width, dst_uv, target_width,
                    target_width, target_height, libyuv::kFilterLinear);

  scaled_frame.UpdateBuffer(tmp_buffer_.data(), scaled_resolution);
  scaled_frame.SetWidth(target_width);
  scaled_frame.SetHeight(target_height);
  scaled_frame.SetSize(scaled_resolution);

  return 0;
}
}  // namespace minirtc