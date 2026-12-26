#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfmediaengine.h>
#include <wrl.h>

#include <cstdio>

using Microsoft::WRL::ClassicCom;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Make;
using Microsoft::WRL::RuntimeClass;
using Microsoft::WRL::RuntimeClassFlags;

class SourceNotify final
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>,
                          IMFMediaSourceExtensionNotify> {
 public:
  void STDMETHODCALLTYPE OnSourceOpen() override {}
  void STDMETHODCALLTYPE OnSourceEnded() override {}
  void STDMETHODCALLTYPE OnSourceClose() override {}
};

HRESULT CheckResult(const char* step, HRESULT result) {
  std::printf("%s returned 0x%08lX\n", step,
              static_cast<unsigned long>(result));
  return result;
}

HRESULT CheckMediaSource() {
  ComPtr<IMFMediaEngineClassFactoryEx> factory;
  HRESULT hr = CheckResult(
      "Create Media Engine factory",
      CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr,
                       CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)));
  if (FAILED(hr))
    return hr;

  ComPtr<IMFAttributes> attributes;
  hr = CheckResult("Create attributes", MFCreateAttributes(&attributes, 1));
  if (FAILED(hr))
    return hr;

  auto notify = Make<SourceNotify>();
  if (!notify)
    return E_OUTOFMEMORY;
  hr = CheckResult("Set source callback",
                   attributes->SetUnknown(MF_MSE_CALLBACK, notify.Get()));
  if (FAILED(hr))
    return hr;

  ComPtr<IMFMediaSourceExtension> extension;
  hr = CheckResult("Create Media Source Extension",
                   factory->CreateMediaSourceExtension(0, attributes.Get(),
                                                       &extension));
  if (FAILED(hr))
    return hr;

  // Chromium's Media Engine extension resolves an IMFMediaSource. Confirm
  // the native source exposes that interface before developing an adapter.
  ComPtr<IMFMediaSource> source;
  hr = CheckResult("Query IMFMediaSource", extension.As(&source));
  if (FAILED(hr))
    return hr;

  return CheckResult("Shut down native source", source->Shutdown());
}

int main() {
  HRESULT hr = CheckResult("Initialize COM",
                           CoInitializeEx(nullptr, COINIT_MULTITHREADED));
  if (FAILED(hr))
    return 1;

  hr = CheckResult("Start Media Foundation", MFStartup(MF_VERSION));
  if (SUCCEEDED(hr)) {
    hr = CheckMediaSource();
    MFShutdown();
  }
  CoUninitialize();
  return FAILED(hr) ? 1 : 0;
}
