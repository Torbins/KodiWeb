// CEF owns the capture texture only for the duration of OnAcceleratedPaint.
// Copy into an independent GPU snapshot before returning it to CEF's pool.
#include <d3d11_1.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

extern "C" HANDLE kodiweb_snapshot_texture(HANDLE sourceHandle, int x, int y, int w, int h)
{
  static ComPtr<ID3D11Device1> device;
  static ComPtr<ID3D11DeviceContext> context;
  if (device && FAILED(device->GetDeviceRemovedReason()))
  {
    context.Reset();
    device.Reset();
  }
  if (!device)
  {
    ComPtr<ID3D11Device> base;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                 D3D11_SDK_VERSION, &base, nullptr, &context)) ||
        FAILED(base.As(&device)))
      return nullptr;
  }
  ComPtr<ID3D11Texture2D> source;
  if (FAILED(device->OpenSharedResource1(sourceHandle, IID_PPV_ARGS(&source))))
    return nullptr;
  D3D11_TEXTURE2D_DESC desc{};
  source->GetDesc(&desc);
  if (x < 0 || y < 0 || w <= 0 || h <= 0 ||
      static_cast<UINT64>(x) + w > desc.Width || static_cast<UINT64>(y) + h > desc.Height ||
      (desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM && desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM))
    return nullptr;

  D3D11_BOX box{static_cast<UINT>(x), static_cast<UINT>(y), 0,
                static_cast<UINT>(x + w), static_cast<UINT>(y + h), 1};
  desc.Width = w;
  desc.Height = h;
  desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  desc.CPUAccessFlags = 0;
  desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
  ComPtr<ID3D11Texture2D> snapshot;
  ComPtr<IDXGIResource1> resource;
  ComPtr<ID3D11Query> copied;
  const D3D11_QUERY_DESC event{D3D11_QUERY_EVENT, 0};
  if (FAILED(device->CreateTexture2D(&desc, nullptr, &snapshot)) ||
      FAILED(snapshot.As(&resource)) || FAILED(device->CreateQuery(&event, &copied)))
    return nullptr;

  ComPtr<IDXGIKeyedMutex> mutex;
  source.As(&mutex);
  if (mutex && mutex->AcquireSync(0, 100) != S_OK)
    return nullptr;
  context->CopySubresourceRegion(snapshot.Get(), 0, 0, 0, 0, source.Get(), 0, &box);
  context->End(copied.Get());
  context->Flush();
  HRESULT result;
  while ((result = context->GetData(copied.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH)) == S_FALSE)
    Sleep(1);
  if (mutex)
    mutex->ReleaseSync(0);
  if (FAILED(result))
    return nullptr;

  HANDLE handle = nullptr;
  return SUCCEEDED(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &handle))
             ? handle
             : nullptr;
}
