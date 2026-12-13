#include "sgh_gpu_capture.h"

#include <d3d10.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <windows.graphics.capture.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Graphics.DirectX.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgdx = winrt::Windows::Graphics::DirectX;
namespace wd3d = winrt::Windows::Graphics::DirectX::Direct3D11;

extern "C" HRESULT __stdcall CreateDirect3D11DeviceFromDXGIDevice(
    ::IDXGIDevice* dxgi_device, ::IInspectable** graphics_device);

namespace sgh {
namespace {

#pragma comment(lib, "d3dcompiler.lib")

constexpr int kDamageBlock = 32;   // block size used by the damage map
constexpr int kDamageSample = 8;   // luma sampling step inside a block

struct __declspec(uuid("A9B3D012-3DF2-4EE3-B8D1-8695F457D3C1"))
    IDirect3DDxgiInterfaceAccess : ::IUnknown {
  virtual HRESULT __stdcall GetInterface(GUID const& id, void** object) = 0;
};

template <typename T>
winrt::com_ptr<T> GetDxgiInterface(winrt::Windows::Foundation::IInspectable const& object) {
  auto access = object.as<IDirect3DDxgiInterfaceAccess>();
  winrt::com_ptr<T> result;
  winrt::check_hresult(
      access->GetInterface(winrt::guid_of<T>(), result.put_void()));
  return result;
}

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// Windows.Graphics.Capture delivers on the compositor tick, which never lines
// up exactly with 1000/fps. Without a tolerance a 60 fps request silently
// degrades to 30 fps, so the gate keeps a couple of milliseconds of slack.
bool FrameAllowed(int64_t now_ms, int64_t last_ms, int target_fps) {
  if (target_fps <= 0 || last_ms == 0) return true;
  const int64_t interval = 1000 / target_fps - 2;
  return now_ms - last_ms >= (interval > 0 ? interval : 1);
}

}  // namespace

struct GpuDesktopCapture::Impl {
  GpuDesktopCapture* owner = nullptr;
  // D3D11 / DXGI
  winrt::com_ptr<ID3D11Device> device;
  winrt::com_ptr<ID3D11DeviceContext> context;
  wd3d::IDirect3DDevice direct_device{nullptr};

  // Windows.Graphics.Capture
  wgc::GraphicsCaptureItem item{nullptr};
  wgc::Direct3D11CaptureFramePool frame_pool{nullptr};
  wgc::GraphicsCaptureSession session{nullptr};
  winrt::event_token frame_token{};
  bool frame_token_valid = false;
  winrt::Windows::Graphics::SizeInt32 frame_size{0, 0};

  // GPU BGRA -> NV12. Neither the Windows video processor nor NV12 frame
  // delivery is available on every driver, so the conversion is done by a
  // pixel shader that renders straight into the two NV12 planes.
  winrt::com_ptr<ID3D11Texture2D> bgra_texture;
  winrt::com_ptr<ID3D11ShaderResourceView> bgra_srv;
  winrt::com_ptr<ID3D11Texture2D> nv12_texture;
  winrt::com_ptr<ID3D11RenderTargetView> y_rtv;
  winrt::com_ptr<ID3D11RenderTargetView> uv_rtv;
  winrt::com_ptr<ID3D11Texture2D> staging_texture;
  winrt::com_ptr<ID3D11VertexShader> vertex_shader;
  winrt::com_ptr<ID3D11PixelShader> y_shader;
  winrt::com_ptr<ID3D11PixelShader> uv_shader;
  winrt::com_ptr<ID3D11SamplerState> sampler;

  // Packed NV12 handed to the encoder.
  std::vector<uint8_t> packed;
  std::vector<uint8_t> previous_luma;
  int damage_width = 0;
  int damage_height = 0;
  int blocks_x = 0;
  int blocks_y = 0;
  // Windows.Graphics.Capture can deliver NV12 directly, in which case the
  // colour conversion is done on the GPU by DWM and no video processor is
  // needed at all.
  bool source_is_nv12 = false;
  winrt::com_ptr<ID3D11Texture2D> nv12_staging;

  std::mutex lock;
  FrameCallback on_frame;
  int target_fps = 60;
  int target_width = 0;
  int target_height = 0;
  int out_width = 0;
  int out_height = 0;
  int64_t last_delivery_ms = 0;
  bool gpu_ready = false;
  bool stopped = false;

  int CreateDevice();
  int CreateBlitTargets(int src_w, int src_h, int dst_w, int dst_h);
  int CreateShaders();
  int CreateNv12Staging(int width, int height);
  void OnFrameArrived(wgc::Direct3D11CaptureFramePool const& sender,
                      winrt::Windows::Foundation::IInspectable const& args);
  bool MapAndDeliver(winrt::com_ptr<ID3D11Texture2D> const& bgra);
  bool DeliverNativeNv12(winrt::com_ptr<ID3D11Texture2D> const& texture);
  void PackNv12(void* mapped_data, UINT row_pitch);
  int DamageBlocks(const uint8_t* luma, int width, int height, int stride,
                   bool* full);
};

int GpuDesktopCapture::Impl::CreateDevice() {
  UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
  D3D_DRIVER_TYPE types[] = {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP};
  HRESULT hr = E_FAIL;
  for (auto type : types) {
    hr = D3D11CreateDevice(nullptr, type, nullptr, flags, nullptr, 0,
                           D3D11_SDK_VERSION, device.put(), nullptr,
                           context.put());
    if (SUCCEEDED(hr)) break;
  }
  if (FAILED(hr)) return -1;

  // Multithread protection: the frame callback runs on a capture pool thread
  // while the owner thread may stop the session.
  winrt::com_ptr<ID3D10Multithread> multithread;
  if (SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(multithread.put())))) {
    multithread->SetMultithreadProtected(TRUE);
  }

  winrt::com_ptr<::IInspectable> inspectable;
  hr = CreateDirect3D11DeviceFromDXGIDevice(device.as<IDXGIDevice>().get(),
                                            inspectable.put());
  if (FAILED(hr)) return -1;
  direct_device = inspectable.as<wd3d::IDirect3DDevice>();
  return 0;
}

namespace {

// Renders BGRA into the Y and interleaved UV planes of an NV12 texture. This is
// the GPU replacement for the CPU ARGBToNV12 call the upstream capturer made for
// every frame.
constexpr char kShaderSource[] = R"(
Texture2D<float4> Src : register(t0);
sampler Linear : register(s0);

struct VSOut {
  float4 pos : SV_Position;
  float2 uv : TEXCOORD0;
};

VSOut VSMain(uint id : SV_VertexID) {
  VSOut o;
  float2 p = float2((id << 1) & 2, id & 2);
  o.pos = float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
  o.uv = p;
  return o;
}

float4 PSY(VSOut i) : SV_Target {
  float3 c = Src.Sample(Linear, i.uv).rgb;
  float y = dot(c, float3(0.2126, 0.7152, 0.0722));
  // Full range RGB to studio range BT.709 luma.
  return float4(saturate(y * 0.859 + 0.0627), 0.0, 0.0, 1.0);
}

float4 PSUV(VSOut i) : SV_Target {
  float3 c = Src.Sample(Linear, i.uv).rgb;
  float y = dot(c, float3(0.2126, 0.7152, 0.0722));
  float u = 0.5 + 0.5643 * (c.b - y);
  float v = 0.5 + 0.7133 * (c.r - y);
  return float4(saturate(u), saturate(v), 0.0, 1.0);
}
)";

}  // namespace

int GpuDesktopCapture::Impl::CreateShaders() {
  if (vertex_shader && y_shader && uv_shader && sampler) return 0;

  winrt::com_ptr<ID3DBlob> vs_blob;
  winrt::com_ptr<ID3DBlob> y_blob;
  winrt::com_ptr<ID3DBlob> uv_blob;
  winrt::com_ptr<ID3DBlob> error_blob;
  const UINT compile_flags = D3DCOMPILE_OPTIMIZATION_LEVEL3;

  HRESULT hr = D3DCompile(kShaderSource, sizeof(kShaderSource) - 1, nullptr,
                          nullptr, nullptr, "VSMain", "vs_4_0", compile_flags, 0,
                          vs_blob.put(), error_blob.put());
  if (FAILED(hr)) {
    if (owner) {
      owner->last_error_step_ = 5;
      owner->last_error_hr_ = static_cast<long>(hr);
    }
    return -1;
  }
  hr = D3DCompile(kShaderSource, sizeof(kShaderSource) - 1, nullptr, nullptr,
                  nullptr, "PSY", "ps_4_0", compile_flags, 0, y_blob.put(),
                  error_blob.put());
  if (FAILED(hr)) return -1;
  hr = D3DCompile(kShaderSource, sizeof(kShaderSource) - 1, nullptr, nullptr,
                  nullptr, "PSUV", "ps_4_0", compile_flags, 0, uv_blob.put(),
                  error_blob.put());
  if (FAILED(hr)) return -1;

  if (FAILED(device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                        vs_blob->GetBufferSize(), nullptr,
                                        vertex_shader.put()))) {
    return -1;
  }
  if (FAILED(device->CreatePixelShader(y_blob->GetBufferPointer(),
                                       y_blob->GetBufferSize(), nullptr,
                                       y_shader.put()))) {
    return -1;
  }
  if (FAILED(device->CreatePixelShader(uv_blob->GetBufferPointer(),
                                       uv_blob->GetBufferSize(), nullptr,
                                       uv_shader.put()))) {
    return -1;
  }

  D3D11_SAMPLER_DESC sampler_desc{};
  sampler_desc.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
  sampler_desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampler_desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampler_desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampler_desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
  sampler_desc.MaxLOD = D3D11_FLOAT32_MAX;
  if (FAILED(device->CreateSamplerState(&sampler_desc, sampler.put()))) {
    return -1;
  }
  return 0;
}

int GpuDesktopCapture::Impl::CreateBlitTargets(int src_w, int src_h, int dst_w,
                                               int dst_h) {
  bgra_texture = nullptr;
  bgra_srv = nullptr;
  nv12_texture = nullptr;
  y_rtv = nullptr;
  uv_rtv = nullptr;
  staging_texture = nullptr;

  if (CreateShaders() != 0) return -1;

  D3D11_TEXTURE2D_DESC texture_desc{};
  texture_desc.Width = static_cast<UINT>(src_w);
  texture_desc.Height = static_cast<UINT>(src_h);
  texture_desc.MipLevels = 1;
  texture_desc.ArraySize = 1;
  texture_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  texture_desc.SampleDesc.Count = 1;
  texture_desc.Usage = D3D11_USAGE_DEFAULT;
  texture_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  if (FAILED(device->CreateTexture2D(&texture_desc, nullptr, bgra_texture.put()))) {
    return -1;
  }
  D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
  srv_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  srv_desc.Texture2D.MipLevels = 1;
  if (FAILED(device->CreateShaderResourceView(bgra_texture.get(), &srv_desc,
                                              bgra_srv.put()))) {
    return -1;
  }

  texture_desc.Width = static_cast<UINT>(dst_w);
  texture_desc.Height = static_cast<UINT>(dst_h);
  texture_desc.Format = DXGI_FORMAT_NV12;
  texture_desc.BindFlags = D3D11_BIND_RENDER_TARGET;
  if (FAILED(device->CreateTexture2D(&texture_desc, nullptr, nv12_texture.put()))) {
    return -1;
  }

  D3D11_RENDER_TARGET_VIEW_DESC rtv_desc{};
  rtv_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
  rtv_desc.Texture2D.MipSlice = 0;
  rtv_desc.Format = DXGI_FORMAT_R8_UNORM;
  if (FAILED(device->CreateRenderTargetView(nv12_texture.get(), &rtv_desc,
                                            y_rtv.put()))) {
    return -1;
  }
  rtv_desc.Format = DXGI_FORMAT_R8G8_UNORM;
  if (FAILED(device->CreateRenderTargetView(nv12_texture.get(), &rtv_desc,
                                            uv_rtv.put()))) {
    return -1;
  }

  texture_desc.Usage = D3D11_USAGE_STAGING;
  texture_desc.BindFlags = 0;
  texture_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  if (FAILED(
          device->CreateTexture2D(&texture_desc, nullptr, staging_texture.put()))) {
    return -1;
  }

  out_width = dst_w;
  out_height = dst_h;
  packed.assign(static_cast<size_t>(dst_w) * dst_h * 3 / 2, 0);
  previous_luma.clear();
  damage_width = dst_w;
  damage_height = dst_h;
  blocks_x = (dst_w + kDamageBlock - 1) / kDamageBlock;
  blocks_y = (dst_h + kDamageBlock - 1) / kDamageBlock;
  gpu_ready = true;
  return 0;
}

int GpuDesktopCapture::Impl::DamageBlocks(const uint8_t* luma, int width,
                                          int height, int stride, bool* full) {
  *full = true;
  const size_t luma_size = static_cast<size_t>(width) * height;
  if (previous_luma.size() != luma_size) {
    previous_luma.assign(luma, luma + luma_size);
    return blocks_x * blocks_y;
  }

  int dirty = 0;
  for (int by = 0; by < blocks_y; ++by) {
    for (int bx = 0; bx < blocks_x; ++bx) {
      bool changed = false;
      const int y_end = std::min(height, (by + 1) * kDamageBlock);
      const int x_end = std::min(width, (bx + 1) * kDamageBlock);
      for (int y = by * kDamageBlock; y < y_end && !changed; y += kDamageSample) {
        const uint8_t* row = luma + static_cast<size_t>(y) * stride;
        const uint8_t* prev_row = previous_luma.data() + static_cast<size_t>(y) * width;
        for (int x = bx * kDamageBlock; x < x_end; x += kDamageSample) {
          // A small tolerance keeps animated cursors and dithering from
          // declaring the whole desktop dirty.
          if (std::abs(int(row[x]) - int(prev_row[x])) > 4) {
            changed = true;
            break;
          }
        }
      }
      if (changed) ++dirty;
    }
  }

  std::memcpy(previous_luma.data(), luma, luma_size);
  *full = dirty * 100 >= blocks_x * blocks_y * 60;
  return dirty;
}

bool GpuDesktopCapture::Impl::MapAndDeliver(
    winrt::com_ptr<ID3D11Texture2D> const& bgra) {
  if (!gpu_ready || !bgra) return false;

  context->CopyResource(bgra_texture.get(), bgra.get());

  context->IASetInputLayout(nullptr);
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  context->VSSetShader(vertex_shader.get(), nullptr, 0);
  context->PSSetSamplers(0, 1, sampler.put());
  context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
  context->OMSetDepthStencilState(nullptr, 0);
  context->RSSetScissorRects(0, nullptr);

  ID3D11ShaderResourceView* srv[1] = {bgra_srv.get()};
  context->PSSetShaderResources(0, 1, srv);

  const D3D11_VIEWPORT full_viewport{0.0f,
                                     0.0f,
                                     static_cast<float>(out_width),
                                     static_cast<float>(out_height),
                                     0.0f,
                                     1.0f};
  context->RSSetViewports(1, &full_viewport);
  context->OMSetRenderTargets(1, y_rtv.put(), nullptr);
  context->PSSetShader(y_shader.get(), nullptr, 0);
  context->Draw(3, 0);

  const D3D11_VIEWPORT uv_viewport{0.0f,
                                   0.0f,
                                   static_cast<float>(out_width) / 2.0f,
                                   static_cast<float>(out_height) / 2.0f,
                                   0.0f,
                                   1.0f};
  context->RSSetViewports(1, &uv_viewport);
  context->OMSetRenderTargets(1, uv_rtv.put(), nullptr);
  context->PSSetShader(uv_shader.get(), nullptr, 0);
  context->Draw(3, 0);

  ID3D11ShaderResourceView* no_srv[1] = {nullptr};
  context->PSSetShaderResources(0, 1, no_srv);
  ID3D11RenderTargetView* no_rtv[1] = {nullptr};
  context->OMSetRenderTargets(1, no_rtv, nullptr);

  context->CopyResource(staging_texture.get(), nv12_texture.get());

  D3D11_MAPPED_SUBRESOURCE mapped{};
  if (FAILED(context->Map(staging_texture.get(), 0, D3D11_MAP_READ, 0, &mapped))) {
    if (owner) owner->last_error_step_ = 4;
    return false;
  }

  PackNv12(mapped.pData, mapped.RowPitch);
  context->Unmap(staging_texture.get(), 0);
  return true;
}

void GpuDesktopCapture::Impl::PackNv12(void* mapped_data, UINT row_pitch) {
  const int dst_width = out_width;
  const int dst_height = out_height;
  auto* dst = packed.data();
  const auto* src_y = static_cast<const uint8_t*>(mapped_data);
  for (int y = 0; y < dst_height; ++y) {
    std::memcpy(dst + static_cast<size_t>(y) * dst_width,
                src_y + static_cast<size_t>(y) * row_pitch,
                static_cast<size_t>(dst_width));
  }
  const auto* src_uv = src_y + static_cast<size_t>(row_pitch) * dst_height;
  auto* dst_uv = dst + static_cast<size_t>(dst_width) * dst_height;
  for (int y = 0; y < dst_height / 2; ++y) {
    std::memcpy(dst_uv + static_cast<size_t>(y) * dst_width,
                src_uv + static_cast<size_t>(y) * row_pitch,
                static_cast<size_t>(dst_width));
  }

  bool full_frame = true;
  const int dirty = DamageBlocks(dst, dst_width, dst_height, dst_width, &full_frame);

  CaptureFrame frame;
  frame.nv12 = dst;
  frame.nv12_size = packed.size();
  frame.width = dst_width;
  frame.height = dst_height;
  frame.stride = dst_width;
  frame.dirty_blocks = dirty;
  frame.total_blocks = blocks_x * blocks_y;
  frame.full_frame = full_frame;
  if (owner) owner->frames_delivered_++;
  if (on_frame) on_frame(frame);
}

int GpuDesktopCapture::Impl::CreateNv12Staging(int width, int height) {
  out_width = width & ~1;
  out_height = height & ~1;
  packed.assign(static_cast<size_t>(out_width) * out_height * 3 / 2, 0);
  previous_luma.clear();
  damage_width = out_width;
  damage_height = out_height;
  blocks_x = (out_width + kDamageBlock - 1) / kDamageBlock;
  blocks_y = (out_height + kDamageBlock - 1) / kDamageBlock;

  D3D11_TEXTURE2D_DESC texture_desc{};
  texture_desc.Width = static_cast<UINT>(out_width);
  texture_desc.Height = static_cast<UINT>(out_height);
  texture_desc.MipLevels = 1;
  texture_desc.ArraySize = 1;
  texture_desc.Format = DXGI_FORMAT_NV12;
  texture_desc.SampleDesc.Count = 1;
  texture_desc.Usage = D3D11_USAGE_STAGING;
  texture_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  if (FAILED(device->CreateTexture2D(&texture_desc, nullptr, nv12_staging.put()))) {
    return -1;
  }
  gpu_ready = true;
  return 0;
}

bool GpuDesktopCapture::Impl::DeliverNativeNv12(
    winrt::com_ptr<ID3D11Texture2D> const& texture) {
  if (!gpu_ready || !texture || !nv12_staging) return false;

  context->CopyResource(nv12_staging.get(), texture.get());

  D3D11_MAPPED_SUBRESOURCE mapped{};
  if (FAILED(context->Map(nv12_staging.get(), 0, D3D11_MAP_READ, 0, &mapped))) {
    if (owner) owner->last_error_step_ = 4;
    return false;
  }
  PackNv12(mapped.pData, mapped.RowPitch);
  context->Unmap(nv12_staging.get(), 0);
  return true;
}

void GpuDesktopCapture::Impl::OnFrameArrived(
    wgc::Direct3D11CaptureFramePool const& sender,
    winrt::Windows::Foundation::IInspectable const&) {
  std::lock_guard<std::mutex> guard(lock);
  if (stopped || !on_frame) return;
  if (owner) owner->frames_arrived_++;

  auto frame = sender.TryGetNextFrame();
  if (!frame) return;

  auto texture = GetDxgiInterface<ID3D11Texture2D>(frame.Surface());
  if (!texture) return;

  const auto size = frame.ContentSize();
  if (size.Width <= 0 || size.Height <= 0) return;

  if (source_is_nv12) {
    if (size.Width != frame_size.Width || size.Height != frame_size.Height) {
      frame_size = size;
      if (CreateNv12Staging(size.Width, size.Height) != 0) {
        gpu_ready = false;
        return;
      }
    }
    const int64_t now = NowMs();
    if (!FrameAllowed(now, last_delivery_ms, target_fps)) return;
    last_delivery_ms = now;
    DeliverNativeNv12(texture);
    return;
  }

  if (size.Width != frame_size.Width || size.Height != frame_size.Height) {
    frame_size = size;
    const int dst_w = target_width > 0 ? std::min(target_width, (int)size.Width)
                                       : (int)size.Width;
    const int dst_h = target_height > 0 ? std::min(target_height, (int)size.Height)
                                        : (int)size.Height;
    if (CreateBlitTargets(size.Width, size.Height, dst_w & ~1, dst_h & ~1) != 0) {
      gpu_ready = false;
      return;
    }
  }

  const int64_t now = NowMs();
  if (!FrameAllowed(now, last_delivery_ms, target_fps)) return;
  last_delivery_ms = now;

  MapAndDeliver(texture);
}

int GpuDesktopCapture::Start(HMONITOR monitor, int target_fps,
                             int target_width, int target_height,
                             bool show_cursor, FrameCallback on_frame) {
  Stop();

  impl_ = std::make_unique<Impl>();
  impl_->owner = this;
  impl_->target_fps = target_fps > 0 ? target_fps : 60;
  impl_->target_width = target_width;
  impl_->target_height = target_height;
  impl_->on_frame = std::move(on_frame);
  impl_->stopped = false;
  impl_->last_delivery_ms = 0;

  if (impl_->CreateDevice() != 0) {
    impl_.reset();
    return -1;
  }

  auto factory = winrt::get_activation_factory<wgc::GraphicsCaptureItem>();
  auto interop = factory.as<IGraphicsCaptureItemInterop>();
  winrt::com_ptr<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem> abi_item;
  if (FAILED(interop->CreateForMonitor(
          monitor,
          winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
          abi_item.put_void()))) {
    impl_.reset();
    return -2;
  }
  impl_->item = abi_item.as<wgc::GraphicsCaptureItem>();
  auto item = impl_->item;
  impl_->frame_size = item.Size();

  // Preferred path: let Windows.Graphics.Capture hand over NV12 so the colour
  // conversion happens on the GPU inside DWM and only 1.5 bytes per pixel are
  // read back. Some drivers only expose BGRA, in which case the video processor
  // path below is used.
  try {
    impl_->frame_pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
        impl_->direct_device, wgdx::DirectXPixelFormat::NV12, 3,
        impl_->frame_size);
    impl_->source_is_nv12 = true;
  } catch (const winrt::hresult_error& error) {
    nv12_pool_error_ = static_cast<long>(error.code());
    impl_->frame_pool = nullptr;
  }

  if (!impl_->frame_pool) {
    impl_->source_is_nv12 = false;
    impl_->frame_pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
        impl_->direct_device, wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized,
        3, impl_->frame_size);
  }
  nv12_source_ = impl_->source_is_nv12;
  if (!impl_->frame_pool) {
    impl_.reset();
    return -3;
  }
  impl_->session = impl_->frame_pool.CreateCaptureSession(impl_->item);
  if (!impl_->session) {
    impl_.reset();
    return -3;
  }

  source_width_ = impl_->frame_size.Width;
  source_height_ = impl_->frame_size.Height;

  const int dst_w = target_width > 0 ? std::min(target_width, (int)impl_->frame_size.Width)
                                     : (int)impl_->frame_size.Width;
  const int dst_h = target_height > 0 ? std::min(target_height, (int)impl_->frame_size.Height)
                                      : (int)impl_->frame_size.Height;

  int setup_rc = -1;
  if (impl_->source_is_nv12) {
    setup_rc = impl_->CreateNv12Staging(dst_w & ~1, dst_h & ~1);
  } else {
    setup_rc = impl_->CreateBlitTargets(impl_->frame_size.Width,
                                        impl_->frame_size.Height, dst_w & ~1,
                                        dst_h & ~1);
  }
  if (setup_rc != 0) {
    gpu_path_active_ = false;
  } else {
    gpu_path_active_ = true;
    out_width_ = impl_->out_width;
    out_height_ = impl_->out_height;
  }

  impl_->frame_token = impl_->frame_pool.FrameArrived(
      [impl = impl_.get()](wgc::Direct3D11CaptureFramePool const& sender,
                           winrt::Windows::Foundation::IInspectable const& args) {
        if (impl) impl->OnFrameArrived(sender, args);
      });
  impl_->frame_token_valid = true;

  impl_->session.IsCursorCaptureEnabled(show_cursor);
  impl_->session.StartCapture();
  running_ = true;
  return 0;
}

void GpuDesktopCapture::Stop() {
  if (!impl_) return;
  {
    std::lock_guard<std::mutex> guard(impl_->lock);
    impl_->stopped = true;
  }
  running_ = false;
  if (impl_->frame_pool && impl_->frame_token_valid) {
    impl_->frame_pool.FrameArrived(impl_->frame_token);
    impl_->frame_token_valid = false;
  }
  if (impl_->session) impl_->session.Close();
  if (impl_->frame_pool) impl_->frame_pool.Close();
  impl_.reset();
  gpu_path_active_ = false;
}

GpuDesktopCapture::GpuDesktopCapture() = default;
GpuDesktopCapture::~GpuDesktopCapture() { Stop(); }

namespace {
BOOL CALLBACK EnumMonitorProc(HMONITOR monitor, HDC, LPRECT, LPARAM data) {
  auto* list = reinterpret_cast<std::vector<MonitorEntry>*>(data);
  MONITORINFOEX info{};
  info.cbSize = sizeof(MONITORINFOEX);
  if (GetMonitorInfo(monitor, &info)) {
    MonitorEntry entry;
    entry.handle = monitor;
    entry.primary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
    entry.left = info.rcMonitor.left;
    entry.top = info.rcMonitor.top;
    entry.right = info.rcMonitor.right;
    entry.bottom = info.rcMonitor.bottom;
    char name[64] = {};
    int written = WideCharToMultiByte(CP_UTF8, 0, info.szDevice, -1, name,
                                     sizeof(name) - 1, nullptr, nullptr);
    if (written > 0) {
      entry.name.assign(name);
      entry.name.erase(std::remove_if(entry.name.begin(), entry.name.end(),
                                      [](unsigned char c) {
                                        return !std::isalnum(c);
                                      }),
                       entry.name.end());
    }
    if (entry.primary) {
      list->insert(list->begin(), entry);
    } else {
      list->push_back(entry);
    }
  }
  return TRUE;
}
}  // namespace

std::vector<MonitorEntry> EnumMonitors() {
  std::vector<MonitorEntry> monitors;
  EnumDisplayMonitors(nullptr, nullptr, EnumMonitorProc,
                      reinterpret_cast<LPARAM>(&monitors));
  return monitors;
}

}  // namespace sgh
