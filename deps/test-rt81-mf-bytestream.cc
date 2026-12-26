#include <windows.h>
#include <dxgiformat.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfmediaengine.h>
#include <shlwapi.h>
#include <wrl.h>

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <vector>

using Microsoft::WRL::ClassicCom;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Make;
using Microsoft::WRL::RuntimeClass;
using Microsoft::WRL::RuntimeClassFlags;

class EngineNotify final
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IMFMediaEngineNotify> {
 public:
  EngineNotify() : complete_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
  ~EngineNotify() override {
    if (complete_)
      CloseHandle(complete_);
  }

  STDMETHODIMP EventNotify(DWORD event, DWORD_PTR, DWORD) override {
    if (event == MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA ||
        event == MF_MEDIA_ENGINE_EVENT_ERROR) {
      event_.store(event);
      SetEvent(complete_);
    }
    return S_OK;
  }

  HANDLE complete() const { return complete_; }
  DWORD event() const { return event_.load(); }

 private:
  HANDLE complete_;
  std::atomic<DWORD> event_{0};
};

HRESULT CheckResult(const char* step, HRESULT result) {
  std::printf("%s returned 0x%08lX\n", step,
              static_cast<unsigned long>(result));
  if (FAILED(result)) {
    char description[512] = {};
    if (FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                       nullptr, static_cast<DWORD>(result), 0, description,
                       static_cast<DWORD>(sizeof(description)), nullptr)) {
      std::printf("%s\n", description);
    }
  }
  return result;
}

HRESULT CreateMemoryByteStream(const wchar_t* filename,
                               IMFByteStream** result) {
  std::ifstream file(std::filesystem::path(filename),
                     std::ios::binary | std::ios::ate);
  if (!file)
    return HRESULT_FROM_WIN32(ERROR_OPEN_FAILED);
  const std::streamoff size = file.tellg();
  if (size <= 0 ||
      size > static_cast<std::streamoff>((std::numeric_limits<UINT>::max)()))
    return E_INVALIDARG;
  std::vector<BYTE> contents(static_cast<size_t>(size));
  if (!file.seekg(0).read(reinterpret_cast<char*>(contents.data()), size))
    return HRESULT_FROM_WIN32(ERROR_READ_FAULT);

  ComPtr<IStream> memory;
  memory.Attach(SHCreateMemStream(contents.data(),
                                  static_cast<UINT>(contents.size())));
  if (!memory)
    return E_OUTOFMEMORY;
  return MFCreateMFByteStreamOnStream(memory.Get(), result);
}

HRESULT LoadMediaStream(IMFMediaEngine* engine, const wchar_t* filename,
                        const EngineNotify& notify) {
  ComPtr<IMFByteStream> stream;
  HRESULT hr = CreateMemoryByteStream(filename, &stream);
  if (FAILED(hr))
    return hr;

  ComPtr<IMFMediaEngineEx> engine_ex;
  hr = engine->QueryInterface(IID_PPV_ARGS(&engine_ex));
  if (FAILED(hr))
    return hr;

  engine->SetPreload(MF_MEDIA_ENGINE_PRELOAD_AUTOMATIC);
  BSTR url = SysAllocString(L"rt81-test.mp4");
  if (!url)
    return E_OUTOFMEMORY;
  hr = engine_ex->SetSourceFromByteStream(stream.Get(), url);
  SysFreeString(url);
  if (FAILED(hr))
    return hr;

  if (WaitForSingleObject(notify.complete(), 15000) != WAIT_OBJECT_0)
    return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
  if (notify.event() == MF_MEDIA_ENGINE_EVENT_ERROR) {
    ComPtr<IMFMediaError> error;
    hr = engine->GetError(&error);
    if (FAILED(hr))
      return hr;
    const HRESULT error_code = error ? error->GetExtendedErrorCode() : E_FAIL;
    return FAILED(error_code) ? error_code : E_FAIL;
  }
  DWORD width = 0;
  DWORD height = 0;
  hr = engine->GetNativeVideoSize(&width, &height);
  if (FAILED(hr))
    return hr;
  std::printf("Native MPEG-4 source reported %lux%lu\n", width, height);
  return width == 64 && height == 64 ? S_OK : E_UNEXPECTED;
}

HRESULT BindPlayReadyKeys(IMFMediaEngineClassFactory* factory,
                            IMFMediaEngine* engine, const wchar_t* store,
                            IMFMediaKeys** media_keys) {
  ComPtr<IMFMediaEngineClassFactoryEx> legacy_factory;
  HRESULT hr = CheckResult("Query legacy Media Engine factory",
                           factory->QueryInterface(IID_PPV_ARGS(&legacy_factory)));
  if (FAILED(hr))
    return hr;

  BSTR key_system = SysAllocString(L"com.microsoft.playready");
  BSTR mime = SysAllocString(L"video/mp4");
  BSTR path = SysAllocString(store);
  if (!key_system || !mime || !path) {
    SysFreeString(path);
    SysFreeString(mime);
    SysFreeString(key_system);
    return E_OUTOFMEMORY;
  }

  BOOL supported = FALSE;
  hr = CheckResult("Check legacy PlayReady for MP4",
                   legacy_factory->IsTypeSupported(mime, key_system, &supported));
  if (SUCCEEDED(hr) && supported) {
    hr = CheckResult("Create legacy PlayReady keys",
                     legacy_factory->CreateMediaKeys(key_system, path, media_keys));
  } else if (SUCCEEDED(hr)) {
    hr = CheckResult("Legacy PlayReady is unavailable on this host",
                     MF_E_UNSUPPORTED_BYTESTREAM_TYPE);
  }
  SysFreeString(path);
  SysFreeString(mime);
  SysFreeString(key_system);
  if (FAILED(hr))
    return hr;

  ComPtr<IMFMediaEngineEME> eme;
  hr = CheckResult("Query Media Engine EME interface",
                   engine->QueryInterface(IID_PPV_ARGS(&eme)));
  if (FAILED(hr))
    return hr;
  return CheckResult("Bind the PlayReady keys to the protected Media Engine",
                     eme->SetMediaKeys(*media_keys));
}

HRESULT OpenByteStream(const wchar_t* filename, const wchar_t* store) {
  ComPtr<IMFMediaEngineClassFactory> factory;
  HRESULT hr = CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr,
                                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
  if (FAILED(hr))
    return hr;

  auto notify = Make<EngineNotify>();
  if (!notify || !notify->complete())
    return E_OUTOFMEMORY;
  ComPtr<IMFAttributes> attributes;
  hr = MFCreateAttributes(&attributes, 3);
  if (FAILED(hr))
    return hr;
  hr = attributes->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notify.Get());
  if (FAILED(hr))
    return hr;
  hr = attributes->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT,
                             DXGI_FORMAT_B8G8R8A8_UNORM);
  if (FAILED(hr))
    return hr;
  hr = attributes->SetUINT32(MF_MEDIA_ENGINE_CONTENT_PROTECTION_FLAGS,
                             MF_MEDIA_ENGINE_ENABLE_PROTECTED_CONTENT);
  if (FAILED(hr))
    return hr;

  ComPtr<IMFMediaEngine> engine;
  hr = CheckResult("Create Media Engine with protected content enabled",
                   factory->CreateInstance(0, attributes.Get(), &engine));
  if (FAILED(hr))
    return hr;

  ComPtr<IMFMediaKeys> keys;
  if (store)
    hr = BindPlayReadyKeys(factory.Get(), engine.Get(), store, &keys);
  if (SUCCEEDED(hr)) {
    hr = CheckResult("Read fragmented MP4 from a memory byte stream",
                     LoadMediaStream(engine.Get(), filename, *notify.Get()));
  }
  engine->Shutdown();
  if (keys)
    keys->Shutdown();
  return hr;
}

int wmain(int argc, wchar_t** argv) {
  if (argc != 2 && argc != 3)
    return 2;
  HRESULT hr = CheckResult("Initialize COM",
                           CoInitializeEx(nullptr, COINIT_MULTITHREADED));
  if (FAILED(hr))
    return 1;
  hr = CheckResult("Start Media Foundation", MFStartup(MF_VERSION));
  if (SUCCEEDED(hr)) {
    hr = OpenByteStream(argv[1], argc == 3 ? argv[2] : nullptr);
    MFShutdown();
  }
  CoUninitialize();
  return FAILED(hr) ? 1 : 0;
}
