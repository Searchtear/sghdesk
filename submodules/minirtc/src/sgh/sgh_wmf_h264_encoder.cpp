#include "sgh_wmf_h264_encoder.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#include <dshow.h>  // ICodecAPI is declared in strmif.h
#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mftransform.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstring>
#include <mutex>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "ole32.lib")

using Microsoft::WRL::ComPtr;

namespace sgh {
namespace {

std::once_flag g_mf_start_once;
bool g_mf_started = false;

void EnsureMediaFoundation() {
  std::call_once(g_mf_start_once, []() {
    g_mf_started = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_FULL));
  });
}

bool IsKeyframeSlice(const uint8_t* data, size_t size) {
  // Annex-B: look for a start code followed by a VPS/SPS/PPS or an IDR slice.
  for (size_t i = 0; i + 4 < size; ++i) {
    if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
      const uint8_t nal_type = static_cast<uint8_t>(data[i + 3] & 0x1f);
      if (nal_type == 5 || nal_type == 7) return true;
      i += 2;
    }
  }
  return false;
}

HRESULT SetCodecUint(ICodecAPI* api, const GUID& id, ULONG value) {
  if (!api) return E_NOINTERFACE;
  VARIANT var{};
  var.vt = VT_UI4;
  var.ulVal = value;
  return api->SetValue(&id, &var);
}

HRESULT SetCodecBool(ICodecAPI* api, const GUID& id, bool value) {
  if (!api) return E_NOINTERFACE;
  VARIANT var{};
  var.vt = VT_BOOL;
  var.boolVal = value ? VARIANT_TRUE : VARIANT_FALSE;
  return api->SetValue(&id, &var);
}

bool IsCodecSupported(ICodecAPI* api, const GUID& id) {
  if (!api) return false;
  VARIANT var{};
  VariantInit(&var);
  const bool supported = SUCCEEDED(api->IsSupported(&id)) &&
                         SUCCEEDED(api->GetValue(&id, &var));
  VariantClear(&var);
  return supported;
}

}  // namespace

struct WmfH264Encoder::Impl {
  ComPtr<IMFTransform> transform;
  ComPtr<IMFMediaEventGenerator> event_generator;
  ComPtr<ICodecAPI> codec_api;
  bool async = false;
  bool need_input = false;
  bool provides_samples = false;
  DWORD output_buffer_size = 512 * 1024;
  LONGLONG frame_duration = 166667;
  LONGLONG timestamp = 0;
  int width = 0;
  int height = 0;
  int bitrate = 0;
  bool draining = false;

  int ConfigureOutputType(int bitrate_bps, int max_bitrate_bps);
  void Pump(const WmfPacketCallback& on_packet, bool force_keyframe);
  int Feed(const uint8_t* nv12, size_t size, int stride, bool keyframe);
  void DoOutput(const WmfPacketCallback& on_packet);
  int ApplyRateControl(int bitrate_bps, int max_bitrate_bps);
};

int WmfH264Encoder::Impl::ApplyRateControl(int bitrate_bps, int max_bitrate_bps) {
  if (!codec_api) return -1;
  // Constant bitrate with a shallow buffer keeps latency flat, and the ceiling
  // allows an IDR or a busy screen to spend more without stalling the stream.
  SetCodecUint(codec_api.Get(), CODECAPI_AVEncCommonRateControlMode,
               eAVEncCommonRateControlMode_CBR);
  SetCodecUint(codec_api.Get(), CODECAPI_AVEncCommonMeanBitRate,
               static_cast<ULONG>(bitrate_bps));
  SetCodecUint(codec_api.Get(), CODECAPI_AVEncCommonMaxBitRate,
               static_cast<ULONG>(std::max(bitrate_bps, max_bitrate_bps)));
  SetCodecUint(codec_api.Get(), CODECAPI_AVEncCommonBufferSize,
               static_cast<ULONG>(std::max(bitrate_bps / 4, 64 * 1024)));
  return 0;
}

int WmfH264Encoder::Impl::ConfigureOutputType(int bitrate_bps,
                                              int max_bitrate_bps) {
  const UINT32 profiles[] = {eAVEncH264VProfile_High, eAVEncH264VProfile_Main,
                             eAVEncH264VProfile_Base};
  for (UINT32 profile : profiles) {
    ComPtr<IMFMediaType> output;
    if (FAILED(MFCreateMediaType(&output))) return -1;
    output->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    output->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    output->SetUINT32(MF_MT_AVG_BITRATE, static_cast<UINT32>(bitrate_bps));
    output->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    output->SetUINT32(MF_MT_MPEG2_PROFILE, profile);
    MFSetAttributeSize(output.Get(), MF_MT_FRAME_SIZE,
                       static_cast<UINT32>(width), static_cast<UINT32>(height));
    MFSetAttributeRatio(output.Get(), MF_MT_FRAME_RATE, 60, 1);
    MFSetAttributeRatio(output.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    output->SetUINT32(MF_LOW_LATENCY, TRUE);
    if (SUCCEEDED(transform->SetOutputType(0, output.Get(), 0))) {
      ApplyRateControl(bitrate_bps, max_bitrate_bps);
      return 0;
    }
  }
  return -1;
}

void WmfH264Encoder::Impl::DoOutput(const WmfPacketCallback& on_packet) {
  if (!transform) return;

  MFT_OUTPUT_STREAM_INFO stream_info{};
  if (FAILED(transform->GetOutputStreamInfo(0, &stream_info))) return;

  MFT_OUTPUT_DATA_BUFFER output{};
  output.dwStreamID = 0;

  ComPtr<IMFSample> sample;
  ComPtr<IMFMediaBuffer> buffer;
  if (!(stream_info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
    const DWORD size = std::max<DWORD>(
        {stream_info.cbSize, output_buffer_size, 256u * 1024u});
    if (FAILED(MFCreateMemoryBuffer(size, &buffer))) return;
    if (FAILED(MFCreateSample(&sample))) return;
    sample->AddBuffer(buffer.Get());
    output.pSample = sample.Get();
  }

  DWORD status = 0;
  HRESULT hr = transform->ProcessOutput(0, 1, &output, &status);

  if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
    // The encoder revealed its real output type (profile/level/SPS-PPS).
    int index = 0;
    while (true) {
      ComPtr<IMFMediaType> available;
      if (FAILED(transform->GetOutputAvailableType(0, index, &available))) break;
      if (SUCCEEDED(transform->SetOutputType(0, available.Get(), 0))) break;
      ++index;
    }
    if (output.pEvents) output.pEvents->Release();
    return;
  }
  if (FAILED(hr)) {
    if (output.pEvents) output.pEvents->Release();
    return;
  }

  IMFMediaBuffer* out_buffer = nullptr;
  if (output.pSample &&
      SUCCEEDED(output.pSample->ConvertToContiguousBuffer(&out_buffer)) &&
      out_buffer) {
    BYTE* data = nullptr;
    DWORD length = 0;
    if (SUCCEEDED(out_buffer->Lock(&data, nullptr, &length)) && data &&
        length > 0 && on_packet) {
      on_packet(data, length, IsKeyframeSlice(data, length));
    }
    out_buffer->Unlock();
    out_buffer->Release();
  }

  if (output.pSample && (stream_info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
    output.pSample->Release();
  }
  if (output.pEvents) output.pEvents->Release();
}

void WmfH264Encoder::Impl::Pump(const WmfPacketCallback& on_packet,
                                bool force_keyframe) {
  if (!transform) return;

  if (!async) {
    // Synchronous MFT: drain what is ready. MF_E_TRANSFORM_NEED_MORE_INPUT is
    // the normal "nothing yet" answer.
    DoOutput(on_packet);
    return;
  }

  bool processed_output = false;
  while (true) {
    ComPtr<IMFMediaEvent> event;
    HRESULT hr = event_generator ? event_generator->GetEvent(MF_EVENT_FLAG_NO_WAIT, &event)
                                 : E_NOINTERFACE;
    if (hr != S_OK || !event) break;

    MediaEventType type = MEUnknown;
    event->GetType(&type);
    if (type == METransformNeedInput) {
      need_input = true;
    } else if (type == METransformHaveOutput) {
      DoOutput(on_packet);
      processed_output = true;
    } else if (type == METransformDrainComplete) {
      draining = false;
    }
  }
  if (!processed_output) {
    // Some drivers post METransformHaveOutput only once; a non-blocking drain
    // keeps the queue moving without risking a deadlock.
    DoOutput(on_packet);
  }
  (void)force_keyframe;
}

int WmfH264Encoder::Impl::Feed(const uint8_t* nv12, size_t size, int stride,
                               bool keyframe) {
  if (!transform || !nv12) return -1;
  const size_t expected = static_cast<size_t>(width) * height * 3 / 2;
  if (stride < width || size < expected) return -1;

  ComPtr<IMFMediaBuffer> buffer;
  if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(expected), &buffer))) {
    return -1;
  }
  BYTE* dst = nullptr;
  if (FAILED(buffer->Lock(&dst, nullptr, nullptr)) || !dst) return -1;

  for (int y = 0; y < height; ++y) {
    std::memcpy(dst + static_cast<size_t>(y) * width,
                nv12 + static_cast<size_t>(y) * stride,
                static_cast<size_t>(width));
  }
  const uint8_t* src_uv = nv12 + static_cast<size_t>(stride) * height;
  uint8_t* dst_uv = dst + static_cast<size_t>(width) * height;
  for (int y = 0; y < height / 2; ++y) {
    std::memcpy(dst_uv + static_cast<size_t>(y) * width,
                src_uv + static_cast<size_t>(y) * stride,
                static_cast<size_t>(width));
  }
  buffer->Unlock();
  buffer->SetCurrentLength(static_cast<DWORD>(expected));

  ComPtr<IMFSample> sample;
  if (FAILED(MFCreateSample(&sample))) return -1;
  sample->AddBuffer(buffer.Get());
  sample->SetSampleTime(timestamp);
  sample->SetSampleDuration(frame_duration);
  timestamp += frame_duration;

  if (keyframe) {
    sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
    if (codec_api) {
      SetCodecUint(codec_api.Get(), CODECAPI_AVEncVideoForceKeyFrame, 1);
    }
  }

  const HRESULT hr = transform->ProcessInput(0, sample.Get(), 0);
  if (FAILED(hr)) return -2;
  return 0;
}

WmfH264Encoder::WmfH264Encoder() = default;

WmfH264Encoder::~WmfH264Encoder() { Shutdown(); }

bool WmfH264Encoder::HardwareEncoderAvailable() {
  EnsureMediaFoundation();
  if (!g_mf_started) return false;

  MFT_REGISTER_TYPE_INFO input_info{MFMediaType_Video, MFVideoFormat_NV12};
  MFT_REGISTER_TYPE_INFO output_info{MFMediaType_Video, MFVideoFormat_H264};
  IMFActivate** activates = nullptr;
  UINT32 count = 0;
  const bool found = SUCCEEDED(MFTEnumEx(
      MFT_CATEGORY_VIDEO_ENCODER,
      MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, &input_info,
      &output_info, &activates, &count)) &&
      count > 0;
  if (activates) {
    for (UINT32 i = 0; i < count; ++i) {
      if (activates[i]) activates[i]->Release();
    }
    CoTaskMemFree(activates);
  }
  return found;
}

int WmfH264Encoder::Init(const WmfEncoderConfig& config) {
  Shutdown();
  EnsureMediaFoundation();
  if (!g_mf_started) return -1;

  config_ = config;
  config_.width &= ~1;
  config_.height &= ~1;
  if (config_.width < 64 || config_.height < 64) return -1;

  MFT_REGISTER_TYPE_INFO input_info{MFMediaType_Video, MFVideoFormat_NV12};
  MFT_REGISTER_TYPE_INFO output_info{MFMediaType_Video, MFVideoFormat_H264};

  IMFActivate** activates = nullptr;
  UINT32 count = 0;
  const UINT32 flags = MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER |
                       MFT_ENUM_FLAG_ASYNCMFT;
  if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, &input_info,
                       &output_info, &activates, &count))) {
    return -2;
  }
  if (count == 0) {
    if (activates) CoTaskMemFree(activates);
    return -2;
  }

  int result = -3;
  for (UINT32 i = 0; i < count && result != 0; ++i) {
    auto* impl = new Impl();
    impl->width = config_.width;
    impl->height = config_.height;
    impl->bitrate = config_.bitrate_bps;
    impl->frame_duration = 10'000'000LL / std::max(1, config_.fps);

    HRESULT hr = activates[i]->ActivateObject(IID_PPV_ARGS(&impl->transform));
    if (FAILED(hr) || !impl->transform) {
      delete impl;
      continue;
    }

    ComPtr<IMFAttributes> attributes;
    if (SUCCEEDED(impl->transform->GetAttributes(&attributes)) && attributes) {
      UINT32 is_async = 0;
      if (SUCCEEDED(attributes->GetUINT32(MF_TRANSFORM_ASYNC, &is_async)) &&
          is_async) {
        if (FAILED(attributes->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE))) {
          delete impl;
          continue;
        }
        impl->async = true;
      }
    }

    impl->transform.As(&impl->codec_api);
    if (impl->async) {
      impl->transform.As(&impl->event_generator);
      if (!impl->event_generator) {
        delete impl;
        continue;
      }
    }

    if (impl->codec_api) {
      if (config_.low_latency) {
        SetCodecBool(impl->codec_api.Get(), CODECAPI_AVLowLatencyMode, true);
      }
      SetCodecUint(impl->codec_api.Get(), CODECAPI_AVEncMPVDefaultBPictureCount, 0);
      SetCodecUint(impl->codec_api.Get(), CODECAPI_AVEncMPVGOPSize,
                   static_cast<ULONG>(config_.gop));
      SetCodecUint(impl->codec_api.Get(), CODECAPI_AVEncCommonQualityVsSpeed,
                   static_cast<ULONG>(config_.quality_vs_speed));
      // Screen content: keep flat UI areas at full fidelity instead of letting
      // the encoder steal bits from them.
      SetCodecBool(impl->codec_api.Get(),
                   CODECAPI_AVEncVideoEnableSpatialAdaptiveQuantization, false);
      if (IsCodecSupported(impl->codec_api.Get(), CODECAPI_AVEncH264CABACEnable)) {
        SetCodecBool(impl->codec_api.Get(), CODECAPI_AVEncH264CABACEnable, true);
      }
    }

    if (impl->ConfigureOutputType(config_.bitrate_bps,
                                  config_.max_bitrate_bps) != 0) {
      delete impl;
      continue;
    }

    ComPtr<IMFMediaType> input;
    if (FAILED(MFCreateMediaType(&input))) {
      delete impl;
      continue;
    }
    input->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    input->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    input->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(input.Get(), MF_MT_FRAME_SIZE,
                       static_cast<UINT32>(config_.width),
                       static_cast<UINT32>(config_.height));
    MFSetAttributeRatio(input.Get(), MF_MT_FRAME_RATE, 60, 1);
    MFSetAttributeRatio(input.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (FAILED(impl->transform->SetInputType(0, input.Get(), 0))) {
      delete impl;
      continue;
    }

    MFT_OUTPUT_STREAM_INFO stream_info{};
    if (SUCCEEDED(impl->transform->GetOutputStreamInfo(0, &stream_info))) {
      impl->provides_samples =
          (stream_info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;
      if (stream_info.cbSize > impl->output_buffer_size) {
        impl->output_buffer_size = stream_info.cbSize;
      }
    }

    impl->transform->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    impl->transform->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    impl->transform->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    std::string friendly = "Hardware H.264 encoder";
    if (attributes) {
      WCHAR name[256] = {};
      UINT32 length = 0;
      if (SUCCEEDED(attributes->GetString(MFT_FRIENDLY_NAME_Attribute, name,
                                          ARRAYSIZE(name), &length)) &&
          length > 0) {
        char utf8[512] = {};
        WideCharToMultiByte(CP_UTF8, 0, name, -1, utf8, sizeof(utf8) - 1,
                            nullptr, nullptr);
        friendly = utf8;
      }
    }

    impl_ = impl;
    name_ = friendly;
    hardware_ = true;
    result = 0;
  }

  for (UINT32 i = 0; i < count; ++i) {
    if (activates[i]) activates[i]->Release();
  }
  CoTaskMemFree(activates);

  if (result != 0) {
    delete impl_;
    impl_ = nullptr;
    hardware_ = false;
  }
  return result;
}

int WmfH264Encoder::Encode(const uint8_t* nv12, size_t size, int stride,
                           bool force_keyframe,
                           const WmfPacketCallback& on_packet) {
  if (!impl_ || !impl_->transform) return -1;

  if (impl_->async && !impl_->need_input) {
    for (int i = 0; i < 200 && !impl_->need_input; ++i) {
      impl_->Pump(on_packet, force_keyframe);
      if (!impl_->need_input) Sleep(1);
    }
    if (!impl_->need_input) return -2;
  }

  const int rc = impl_->Feed(nv12, size, stride, force_keyframe);
  if (rc != 0) return rc;
  impl_->need_input = false;

  for (int i = 0; i < 3; ++i) {
    impl_->Pump(on_packet, false);
  }
  return 0;
}

int WmfH264Encoder::SetBitrate(int bitrate_bps) {
  if (!impl_) return -1;
  impl_->bitrate = bitrate_bps;
  return impl_->ApplyRateControl(bitrate_bps,
                                 bitrate_bps + bitrate_bps / 2);
}

int WmfH264Encoder::ForceKeyFrame() {
  if (!impl_ || !impl_->codec_api) return -1;
  return SUCCEEDED(SetCodecUint(impl_->codec_api.Get(),
                                CODECAPI_AVEncVideoForceKeyFrame, 1))
             ? 0
             : -1;
}

void WmfH264Encoder::Shutdown() {
  if (!impl_) return;
  if (impl_->transform) {
    impl_->transform->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    impl_->transform->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    impl_->transform->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
  }
  impl_->transform.Reset();
  impl_->codec_api.Reset();
  delete impl_;
  impl_ = nullptr;
  hardware_ = false;
}

}  // namespace sgh
