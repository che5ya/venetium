#include <windows.h>
#include <audioclient.h>
#include <dxgiformat.h>
#include <mfapi.h>
#include <mfcontentdecryptionmodule.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfmediaengine.h>
#include <mfreadwrite.h>
#include <shlwapi.h>
#include <wrl.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#undef GetCurrentTime

using Microsoft::WRL::ClassicCom;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::FtmBase;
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

enum class StreamLength { kFixed, kUnknown, kGrowing };

// Expose the fixture's first bytes immediately and delay the rest until the
// reader asks for them. The length can be fixed, unknown or the amount appended.
class StagedReadStream final
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IStream, FtmBase> {
 public:
  StagedReadStream(ComPtr<IStream> source, StreamLength length,
                   ULONGLONG initial_bytes = 32)
      : source_(std::move(source)),
        length_(length),
        initial_bytes_(initial_bytes),
        read_pending_(CreateEventW(nullptr, TRUE, FALSE, nullptr)),
        data_ready_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}

  ~StagedReadStream() override {
    if (read_pending_)
      CloseHandle(read_pending_);
    if (data_ready_)
      CloseHandle(data_ready_);
  }

  bool valid() const { return read_pending_ && data_ready_; }
  bool delayed_read() const { return delayed_read_.load(); }

  void ReleaseRemainingData() {
    if (WaitForSingleObject(read_pending_, 5000) == WAIT_OBJECT_0)
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    SetEvent(data_ready_);
  }

  STDMETHODIMP Read(void* data, ULONG count, ULONG* bytes_read) override {
    std::lock_guard<std::mutex> lock(mutex_);
    ULARGE_INTEGER offset{};
    const HRESULT hr = source_->Seek({}, STREAM_SEEK_CUR, &offset);
    if (FAILED(hr))
      return hr;
    if (count > 0 && (offset.QuadPart >= initial_bytes_ ||
                      count > initial_bytes_ - offset.QuadPart) &&
        WaitForSingleObject(data_ready_, 0) == WAIT_TIMEOUT) {
      delayed_read_.store(true);
      SetEvent(read_pending_);
      if (WaitForSingleObject(data_ready_, 6000) != WAIT_OBJECT_0)
        return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    }
    return source_->Read(data, count, bytes_read);
  }

  STDMETHODIMP Seek(LARGE_INTEGER offset, DWORD origin,
                    ULARGE_INTEGER* position) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (origin == STREAM_SEEK_END &&
        WaitForSingleObject(data_ready_, 0) == WAIT_TIMEOUT) {
      if (length_ == StreamLength::kUnknown)
        return MF_E_BYTESTREAM_UNKNOWN_LENGTH;
      if (length_ == StreamLength::kGrowing) {
        offset.QuadPart += static_cast<LONGLONG>(initial_bytes_);
        origin = STREAM_SEEK_SET;
      }
    }
    return source_->Seek(offset, origin, position);
  }

  STDMETHODIMP Stat(STATSTG* stat, DWORD flags) override {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool pending = WaitForSingleObject(data_ready_, 0) == WAIT_TIMEOUT;
    if (pending && length_ == StreamLength::kUnknown)
      return MF_E_BYTESTREAM_UNKNOWN_LENGTH;
    const HRESULT hr = source_->Stat(stat, flags);
    if (SUCCEEDED(hr) && pending && length_ == StreamLength::kGrowing)
      stat->cbSize.QuadPart = initial_bytes_;
    return hr;
  }

  STDMETHODIMP Write(const void*, ULONG, ULONG*) override {
    return STG_E_ACCESSDENIED;
  }
  STDMETHODIMP SetSize(ULARGE_INTEGER) override { return STG_E_ACCESSDENIED; }
  STDMETHODIMP CopyTo(IStream*, ULARGE_INTEGER, ULARGE_INTEGER*,
                      ULARGE_INTEGER*) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP Commit(DWORD) override { return E_NOTIMPL; }
  STDMETHODIMP Revert() override { return E_NOTIMPL; }
  STDMETHODIMP LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP Clone(IStream**) override { return E_NOTIMPL; }

 private:
  ComPtr<IStream> source_;
  const StreamLength length_;
  const ULONGLONG initial_bytes_;
  HANDLE read_pending_;
  HANDLE data_ready_;
  std::mutex mutex_;
  std::atomic<bool> delayed_read_{false};
};

class NativeSourceExtension final
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>,
                          IMFMediaEngineExtension, FtmBase> {
 public:
  explicit NativeSourceExtension(ComPtr<IUnknown> source)
      : source_(std::move(source)) {}

  STDMETHODIMP CanPlayType(BOOL, BSTR, MF_MEDIA_ENGINE_CANPLAY* answer) override {
    *answer = MF_MEDIA_ENGINE_CANPLAY_NOT_SUPPORTED;
    return S_OK;
  }

  STDMETHODIMP BeginCreateObject(BSTR, IMFByteStream*, MF_OBJECT_TYPE type,
                                 IUnknown** cancel_cookie,
                                 IMFAsyncCallback* callback,
                                 IUnknown* state) override {
    if (cancel_cookie)
      *cancel_cookie = nullptr;
    if (type != MF_OBJECT_MEDIASOURCE)
      return MF_E_UNEXPECTED;
    ComPtr<IMFAsyncResult> result;
    HRESULT hr = MFCreateAsyncResult(source_.Get(), callback, state, &result);
    if (FAILED(hr))
      return hr;
    hr = result->SetStatus(S_OK);
    if (FAILED(hr))
      return hr;
    return callback->Invoke(result.Get());
  }

  STDMETHODIMP CancelObjectCreation(IUnknown*) override { return E_NOTIMPL; }

  STDMETHODIMP EndCreateObject(IMFAsyncResult* result,
                               IUnknown** object) override {
    const HRESULT hr = result->GetStatus();
    if (FAILED(hr))
      return hr;
    return result->GetObject(object);
  }

 private:
  const ComPtr<IUnknown> source_;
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

HRESULT ProbeKeyFactories() {
  ComPtr<IMFMediaEngineClassFactoryEx> legacy_factory;
  HRESULT hr = CheckResult(
      "Query the legacy PlayReady factory",
      CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr,
                       CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&legacy_factory)));
  if (FAILED(hr))
    return hr;

  // Test the SDK's optional parameter in this disposable CI process only.
  BSTR legacy_system = SysAllocString(L"com.microsoft.playready");
  if (!legacy_system)
    return E_OUTOFMEMORY;
  ComPtr<IMFMediaKeys> keys;
  const HRESULT legacy_result = CheckResult(
      "Create legacy PlayReady keys with the optional store path omitted",
      legacy_factory->CreateMediaKeys(legacy_system, nullptr, &keys));
  SysFreeString(legacy_system);
  if (keys)
    keys->Shutdown();

  ComPtr<IMFMediaEngineClassFactory4> modern_factory;
  hr = CheckResult("Query the modern CDM factory interface",
                   legacy_factory.As(&modern_factory));
  if (SUCCEEDED(hr)) {
    constexpr wchar_t kModernPlayReady[] = L"com.microsoft.playready.recommendation";
    ComPtr<IMFContentDecryptionModuleFactory> cdm_factory;
    hr = CheckResult("Create the modern PlayReady CDM factory",
                     modern_factory->CreateContentDecryptionModuleFactory(
                         kModernPlayReady, IID_PPV_ARGS(&cdm_factory)));
    if (SUCCEEDED(hr) && cdm_factory) {
      std::printf("Modern PlayReady reports key system support: %s\n",
                  cdm_factory->IsTypeSupported(kModernPlayReady, nullptr)
                      ? "yes" : "no");
    }
  }

  if (SUCCEEDED(legacy_result) && !keys)
    return E_UNEXPECTED;
  return legacy_result;
}

HRESULT CreateMemoryStream(const wchar_t* filename, IStream** result) {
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
  return memory.CopyTo(result);
}

HRESULT ResolveMp4Source(IMFSourceResolver* resolver,
                         const wchar_t* name,
                         const wchar_t* path,
                         IMFMediaSource** result) {
  ComPtr<IStream> memory;
  HRESULT hr = CreateMemoryStream(path, &memory);
  if (FAILED(hr))
    return hr;

  ComPtr<IMFByteStream> byte_stream;
  hr = MFCreateMFByteStreamOnStream(memory.Get(), &byte_stream);
  if (FAILED(hr))
    return hr;

  MF_OBJECT_TYPE type = MF_OBJECT_INVALID;
  ComPtr<IUnknown> object;
  hr = CheckResult("Resolve an in-memory MP4 source",
                   resolver->CreateObjectFromByteStream(
                       byte_stream.Get(), name, MF_RESOLUTION_MEDIASOURCE,
                       nullptr, &type, &object));
  if (FAILED(hr))
    return hr;
  if (type != MF_OBJECT_MEDIASOURCE || !object)
    return E_UNEXPECTED;
  return object->QueryInterface(IID_PPV_ARGS(result));
}


constexpr DWORD kSecondFragmentOffset = 1579;

HRESULT ReadFragmentSamples(
    IMFByteStream* bytes,
    const std::function<bool()>& additional_bytes_available,
    const std::function<HRESULT()>& on_first_sample,
    bool require_append_after_first_sample) {
  HRESULT hr = S_OK;
  ComPtr<IMFSourceResolver> resolver;
  hr = MFCreateSourceResolver(&resolver);
  if (FAILED(hr))
    return hr;
  MF_OBJECT_TYPE type = MF_OBJECT_INVALID;
  ComPtr<IUnknown> object;
  hr = CheckResult("Resolve the growing fragmented MP4 source",
                   resolver->CreateObjectFromByteStream(
                       bytes, L"rt81-test-fragments.mp4",
                       MF_RESOLUTION_MEDIASOURCE, nullptr, &type, &object));
  if (FAILED(hr))
    return hr;
  if (type != MF_OBJECT_MEDIASOURCE || !object)
    return E_UNEXPECTED;

  ComPtr<IMFMediaSource> source;
  hr = object.As(&source);
  if (FAILED(hr))
    return hr;
  ComPtr<IMFSourceReader> reader;
  hr = CheckResult("Read from the native fragmented MP4 source",
                   MFCreateSourceReaderFromMediaSource(source.Get(), nullptr,
                                                       &reader));
  if (FAILED(hr))
    return hr;

  int samples = 0;
  bool read_initial_fragment_before_append = false;
  for (int i = 0; i < 16; ++i) {
    DWORD flags = 0;
    LONGLONG timestamp = 0;
    ComPtr<IMFSample> sample;
    hr = reader->ReadSample(
        static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, nullptr,
        &flags, &timestamp, &sample);
    if (FAILED(hr))
      return hr;
    if (flags & MF_SOURCE_READERF_ENDOFSTREAM)
      break;
    if (!sample)
      continue;
    ++samples;
    std::printf("Video sample at %lld (100 ns); later bytes available: %s\n",
                timestamp, additional_bytes_available() ? "yes" : "no");
    if (timestamp == 0 && !additional_bytes_available()) {
      read_initial_fragment_before_append = true;
      hr = on_first_sample();
      if (FAILED(hr))
        return hr;
    }
    if (timestamp >= 20'000'000 && additional_bytes_available() &&
        samples >= 5) {
      return !require_append_after_first_sample ||
                     read_initial_fragment_before_append
                 ? S_OK
                 : E_UNEXPECTED;
    }
  }
  return MF_E_END_OF_STREAM;
}

// This generated clear-video fixture has six frames and three fragments.
// Expose its initialization segment and first fragment before the other two.
HRESULT ReadAppendedFragments(const wchar_t* filename, StreamLength length) {
  ComPtr<IStream> memory;
  HRESULT hr = CreateMemoryStream(filename, &memory);
  if (FAILED(hr))
    return hr;
  auto staged = Make<StagedReadStream>(std::move(memory), length,
                                     kSecondFragmentOffset);
  if (!staged || !staged->valid())
    return E_OUTOFMEMORY;
  std::jthread producer([staged] { staged->ReleaseRemainingData(); });

  ComPtr<IMFByteStream> bytes;
  hr = MFCreateMFByteStreamOnStream(staged.Get(), &bytes);
  if (FAILED(hr))
    return hr;
  return ReadFragmentSamples(
      bytes.Get(), [staged] { return staged->delayed_read(); },
      [] { return S_OK; }, length == StreamLength::kGrowing);
}

HRESULT ReadSharedFileFragments(const wchar_t* filename,
                                const wchar_t* temporary_path) {
  std::ifstream file(std::filesystem::path(filename),
                     std::ios::binary | std::ios::ate);
  if (!file)
    return HRESULT_FROM_WIN32(ERROR_OPEN_FAILED);
  const std::streamoff size = file.tellg();
  if (size <= static_cast<std::streamoff>(kSecondFragmentOffset) ||
      size > static_cast<std::streamoff>((std::numeric_limits<DWORD>::max)())) {
    return E_INVALIDARG;
  }
  std::vector<BYTE> contents(static_cast<size_t>(size));
  if (!file.seekg(0).read(reinterpret_cast<char*>(contents.data()), size))
    return HRESULT_FROM_WIN32(ERROR_READ_FAULT);

  HANDLE writer = CreateFileW(temporary_path, GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (writer == INVALID_HANDLE_VALUE)
    return HRESULT_FROM_WIN32(GetLastError());
  auto append = [writer](const BYTE* input, DWORD count) {
    DWORD written = 0;
    if (!WriteFile(writer, input, count, &written, nullptr))
      return HRESULT_FROM_WIN32(GetLastError());
    if (written != count)
      return HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
    if (!FlushFileBuffers(writer))
      return HRESULT_FROM_WIN32(GetLastError());
    return S_OK;
  };

  HRESULT hr = append(contents.data(), kSecondFragmentOffset);
  ComPtr<IMFByteStream> bytes;
  if (SUCCEEDED(hr)) {
    hr = CheckResult("Open the fragment file with write sharing",
                     MFCreateFile(MF_ACCESSMODE_READ, MF_OPENMODE_FAIL_IF_NOT_EXIST,
                                  MF_FILEFLAGS_ALLOW_WRITE_SHARING, temporary_path,
                                  &bytes));
  }
  if (SUCCEEDED(hr)) {
    DWORD capabilities = 0;
    hr = bytes->GetCapabilities(&capabilities);
    if (SUCCEEDED(hr) && !(capabilities & MFBYTESTREAM_SHARE_WRITE))
      hr = E_UNEXPECTED;
    std::printf("Native byte stream capabilities: 0x%08lX\n", capabilities);
  }
  if (SUCCEEDED(hr)) {
    bool appended = false;
    hr = ReadFragmentSamples(
        bytes.Get(), [&appended] { return appended; },
        [&] {
          const HRESULT append_result =
              append(contents.data() + kSecondFragmentOffset,
                     static_cast<DWORD>(size) - kSecondFragmentOffset);
          appended = SUCCEEDED(append_result);
          return CheckResult("Append the remaining MP4 fragments", append_result);
        },
        true);
  }
  if (bytes)
    bytes->Close();
  CloseHandle(writer);
  DeleteFileW(temporary_path);
  return hr;
}

HRESULT CheckAudioVideoTracks(IMFMediaSource* source) {
  ComPtr<IMFPresentationDescriptor> descriptor;
  HRESULT hr = source->CreatePresentationDescriptor(&descriptor);
  if (FAILED(hr))
    return hr;
  DWORD count = 0;
  hr = descriptor->GetStreamDescriptorCount(&count);
  if (FAILED(hr))
    return hr;

  DWORD audio = 0;
  DWORD video = 0;
  for (DWORD index = 0; index < count; ++index) {
    BOOL selected = FALSE;
    ComPtr<IMFStreamDescriptor> stream;
    hr = descriptor->GetStreamDescriptorByIndex(index, &selected, &stream);
    if (FAILED(hr))
      return hr;
    ComPtr<IMFMediaTypeHandler> handler;
    hr = stream->GetMediaTypeHandler(&handler);
    if (FAILED(hr))
      return hr;
    GUID major_type{};
    hr = handler->GetMajorType(&major_type);
    if (FAILED(hr))
      return hr;
    if (major_type == MFMediaType_Audio)
      ++audio;
    if (major_type == MFMediaType_Video)
      ++video;
  }
  std::printf("Native aggregate exposes %lu audio and %lu video streams.\n",
              audio, video);
  return count == 2 && audio == 1 && video == 1 ? S_OK : E_UNEXPECTED;
}

HRESULT CheckProtectedEnvironment(IMFMediaSource* source) {
  ComPtr<IMFPresentationDescriptor> descriptor;
  const HRESULT hr = source->CreatePresentationDescriptor(&descriptor);
  if (FAILED(hr))
    return hr;
  return MFRequireProtectedEnvironment(descriptor.Get());
}

class LegacyNeedKeyNotify final
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>,
                          IMFMediaEngineNeedKeyNotify, FtmBase> {
 public:
  void STDMETHODCALLTYPE NeedKey(const BYTE* data, DWORD size) override {
    if (data && size > 0)
      size_.store(size);
  }

  DWORD size() const { return size_.load(); }

 private:
  std::atomic<DWORD> size_{0};
};

HRESULT CreateMediaEngine(IMFMediaEngineClassFactory* factory,
                          EngineNotify* notify,
                          IMFMediaEngineExtension* extension,
                          IMFMediaEngine** engine,
                          IMFMediaEngineNeedKeyNotify* need_key = nullptr,
                          HWND playback_window = nullptr) {
  ComPtr<IMFAttributes> attributes;
  HRESULT hr = MFCreateAttributes(&attributes, 6);
  if (FAILED(hr))
    return hr;
  hr = attributes->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notify);
  if (FAILED(hr))
    return hr;
  if (playback_window) {
    hr = attributes->SetUINT64(MF_MEDIA_ENGINE_PLAYBACK_HWND,
                               reinterpret_cast<UINT_PTR>(playback_window));
    if (FAILED(hr))
      return hr;
    hr = attributes->SetUINT64(MF_MEDIA_ENGINE_OPM_HWND,
                               reinterpret_cast<UINT_PTR>(playback_window));
    if (FAILED(hr))
      return hr;
    hr = attributes->SetUINT32(MF_MEDIA_ENGINE_AUDIO_CATEGORY,
                               AudioCategory_Media);
  } else {
    hr = attributes->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT,
                               DXGI_FORMAT_B8G8R8A8_UNORM);
  }
  if (FAILED(hr))
    return hr;
  hr = attributes->SetUINT32(MF_MEDIA_ENGINE_CONTENT_PROTECTION_FLAGS,
                             MF_MEDIA_ENGINE_ENABLE_PROTECTED_CONTENT);
  if (FAILED(hr))
    return hr;
  if (extension) {
    hr = attributes->SetUnknown(MF_MEDIA_ENGINE_EXTENSION, extension);
    if (FAILED(hr))
      return hr;
  }
  if (need_key) {
    hr = attributes->SetUnknown(MF_MEDIA_ENGINE_NEEDKEY_CALLBACK, need_key);
    if (FAILED(hr))
      return hr;
  }
  return CheckResult("Create Media Engine with protected content enabled",
                     factory->CreateInstance(0, attributes.Get(), engine));
}

HRESULT WaitForEngineMetadata(IMFMediaEngine* engine, const EngineNotify& notify) {
  if (WaitForSingleObject(notify.complete(), 15000) != WAIT_OBJECT_0)
    return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
  if (notify.event() == MF_MEDIA_ENGINE_EVENT_ERROR) {
    ComPtr<IMFMediaError> error;
    const HRESULT hr = engine->GetError(&error);
    if (FAILED(hr))
      return hr;
    const HRESULT error_code = error ? error->GetExtendedErrorCode() : E_FAIL;
    return FAILED(error_code) ? error_code : E_FAIL;
  }
  return S_OK;
}

HRESULT WaitForVideoMetadata(IMFMediaEngine* engine, const EngineNotify& notify) {
  HRESULT hr = WaitForEngineMetadata(engine, notify);
  if (FAILED(hr))
    return hr;
  DWORD width = 0;
  DWORD height = 0;
  hr = engine->GetNativeVideoSize(&width, &height);
  if (FAILED(hr))
    return hr;
  std::printf("Native MPEG-4 source reported %lux%lu\n", width, height);
  return width == 64 && height == 64 ? S_OK : E_UNEXPECTED;
}


class NativeMseNotify final
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>,
                          IMFMediaSourceExtensionNotify, FtmBase> {
 public:
  NativeMseNotify() : open_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}

  ~NativeMseNotify() override {
    if (open_)
      CloseHandle(open_);
  }

  void STDMETHODCALLTYPE OnSourceOpen() override { SetEvent(open_); }
  void STDMETHODCALLTYPE OnSourceEnded() override {}
  void STDMETHODCALLTYPE OnSourceClose() override {}

  HANDLE open() const { return open_; }

 private:
  HANDLE open_;
};


class NativeBufferNotify final
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>,
                          IMFSourceBufferNotify, FtmBase> {
 public:
  NativeBufferNotify() : updated_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}

  ~NativeBufferNotify() override {
    if (updated_)
      CloseHandle(updated_);
  }

  void STDMETHODCALLTYPE OnUpdateStart() override {}
  void STDMETHODCALLTYPE OnAbort() override {
    result_.store(HRESULT_FROM_WIN32(ERROR_CANCELLED));
  }
  void STDMETHODCALLTYPE OnError(HRESULT hr) override { result_.store(hr); }
  void STDMETHODCALLTYPE OnUpdate() override {}
  void STDMETHODCALLTYPE OnUpdateEnd() override { SetEvent(updated_); }

  bool valid() const { return updated_ != nullptr; }

  HRESULT Append(IMFSourceBuffer* buffer, IStream* input, DWORD size) {
    bytes_.resize(size);
    ULONG count = 0;
    const HRESULT read_result = input->Read(bytes_.data(), size, &count);
    if (FAILED(read_result))
      return read_result;
    if (count != size)
      return HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
    ResetEvent(updated_);
    result_.store(S_OK);
    const HRESULT hr = buffer->Append(bytes_.data(), size);
    if (FAILED(hr))
      return hr;
    if (WaitForSingleObject(updated_, 5000) != WAIT_OBJECT_0)
      return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    return result_.load();
  }

 private:
  HANDLE updated_;
  std::atomic<HRESULT> result_{S_OK};
  std::vector<BYTE> bytes_;
};

HRESULT AddNativeBuffer(IMFMediaSourceExtension* mse, const wchar_t* mime,
                        NativeBufferNotify* notify, IMFSourceBuffer** buffer) {
  BSTR type = SysAllocString(mime);
  if (!type)
    return E_OUTOFMEMORY;
  const HRESULT hr = mse->AddSourceBuffer(
      type, static_cast<IMFSourceBufferNotify*>(notify), buffer);
  SysFreeString(type);
  return hr;
}

HRESULT ReadBufferedEnd(IMFSourceBuffer* buffer, double* end) {
  ComPtr<IMFMediaTimeRange> ranges;
  const HRESULT hr = buffer->GetBuffered(&ranges);
  if (FAILED(hr))
    return hr;
  if (!ranges || ranges->GetLength() != 1)
    return E_UNEXPECTED;
  return ranges->GetEnd(0, end);
}

HRESULT AppendNativeMseTracks(IMFMediaSourceExtension* mse,
                             const wchar_t* video_path,
                             const wchar_t* audio_path,
                             DWORD second_fragment_offset) {
  auto video_notify = Make<NativeBufferNotify>();
  auto audio_notify = Make<NativeBufferNotify>();
  if (!video_notify || !video_notify->valid() || !audio_notify ||
      !audio_notify->valid()) {
    return E_OUTOFMEMORY;
  }
  ComPtr<IMFSourceBuffer> video;
  HRESULT hr = CheckResult("Create the H.264 source buffer",
                           AddNativeBuffer(mse, L"video/mp4; codecs=\"avc1.64000a\"",
                                           video_notify.Get(), &video));
  if (FAILED(hr))
    return hr;
  ComPtr<IMFSourceBuffer> audio;
  hr = CheckResult("Create the AAC source buffer",
                   AddNativeBuffer(mse, L"audio/mp4; codecs=\"mp4a.40.2\"",
                                   audio_notify.Get(), &audio));
  if (FAILED(hr))
    return hr;

  ComPtr<IStream> video_input;
  hr = CreateMemoryStream(video_path, &video_input);
  if (FAILED(hr))
    return hr;
  STATSTG video_info{};
  hr = video_input->Stat(&video_info, STATFLAG_NONAME);
  if (FAILED(hr))
    return hr;
  const DWORD video_size = static_cast<DWORD>(video_info.cbSize.QuadPart);
  if (video_size <= second_fragment_offset)
    return E_INVALIDARG;

  ComPtr<IStream> audio_input;
  hr = CreateMemoryStream(audio_path, &audio_input);
  if (FAILED(hr))
    return hr;
  STATSTG audio_info{};
  hr = audio_input->Stat(&audio_info, STATFLAG_NONAME);
  if (FAILED(hr))
    return hr;
  hr = CheckResult("Append a separate AAC fragmented MP4",
                   audio_notify->Append(audio.Get(), audio_input.Get(),
                                        static_cast<DWORD>(audio_info.cbSize.QuadPart)));
  if (FAILED(hr))
    return hr;

  hr = CheckResult("Append the H.264 initialization and first fragment",
                   video_notify->Append(video.Get(), video_input.Get(),
                                        second_fragment_offset));
  if (FAILED(hr))
    return hr;
  double first_end = 0;
  hr = ReadBufferedEnd(video.Get(), &first_end);
  if (FAILED(hr))
    return hr;
  hr = CheckResult("Append the remaining H.264 fragments",
                   video_notify->Append(video.Get(), video_input.Get(),
                                        video_size - second_fragment_offset));
  if (FAILED(hr))
    return hr;
  double last_end = 0;
  hr = ReadBufferedEnd(video.Get(), &last_end);
  if (FAILED(hr))
    return hr;
  double audio_end = 0;
  hr = ReadBufferedEnd(audio.Get(), &audio_end);
  if (FAILED(hr))
    return hr;
  std::printf("Video buffered end changed from %.2f to %.2f; audio buffered end %.2f\n",
              first_end, last_end, audio_end);
  if (first_end < 0.95 || first_end > 1.05 || last_end < 2.95 || audio_end < 0.9)
    return E_UNEXPECTED;
  return mse->SetEndOfStream(MF_MSE_ERROR_NOERROR);
}

HRESULT VerifyWindowedPlayback(IMFMediaEngine* engine,
                               const EngineNotify& notify) {
  ComPtr<IMFMediaEngineEx> engine_ex;
  HRESULT hr = engine->QueryInterface(IID_PPV_ARGS(&engine_ex));
  if (FAILED(hr))
    return hr;
  hr = CheckResult("Set the default Media Engine playback rate to 1.0",
                   engine->SetDefaultPlaybackRate(1.0));
  if (FAILED(hr))
    return hr;
  hr = CheckResult("Set the current Media Engine playback rate to 1.0",
                   engine->SetPlaybackRate(1.0));
  if (FAILED(hr))
    return hr;
  hr = CheckResult("Start operating system windowed playback", engine->Play());
  if (FAILED(hr))
    return hr;

  const ULONGLONG deadline = GetTickCount64() + 8000;
  double playback_time = 0.0;
  ULONG frames_rendered = 0;
  while (GetTickCount64() < deadline) {
    if (notify.event() == MF_MEDIA_ENGINE_EVENT_ERROR)
      return WaitForEngineMetadata(engine, notify);
    MSG message;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&message);
      DispatchMessageW(&message);
    }
    playback_time = engine->GetCurrentTime();
    PROPVARIANT frames{};
    hr = engine_ex->GetStatistics(MF_MEDIA_ENGINE_STATISTIC_FRAMES_RENDERED,
                                  &frames);
    frames_rendered = SUCCEEDED(hr) && frames.vt == VT_UI4 ? frames.ulVal : 0;
    PropVariantClear(&frames);
    if (playback_time > 0.2 && frames_rendered > 0)
      break;
    MsgWaitForMultipleObjectsEx(0, nullptr, 25, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
  }
  std::printf("Windowed playback time: %.3f; rendered frames: %lu\n",
              playback_time, frames_rendered);
  return playback_time > 0.2 && frames_rendered > 0
             ? S_OK
             : HRESULT_FROM_WIN32(ERROR_TIMEOUT);
}

HRESULT AttachNativeMseToEngine(const wchar_t* video = nullptr,
                                const wchar_t* audio = nullptr,
                                bool encrypted = false,
                                HWND playback_window = nullptr) {
  ComPtr<IMFMediaEngineClassFactoryEx> factory;
  HRESULT hr = CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr,
                                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
  if (FAILED(hr))
    return hr;

  auto source_notify = Make<NativeMseNotify>();
  auto engine_notify = Make<EngineNotify>();
  ComPtr<LegacyNeedKeyNotify> need_key;
  if (encrypted)
    need_key = Make<LegacyNeedKeyNotify>();
  if (!source_notify || !source_notify->open() || !engine_notify ||
      !engine_notify->complete() || (encrypted && !need_key)) {
    return E_OUTOFMEMORY;
  }

  ComPtr<IMFAttributes> attributes;
  hr = MFCreateAttributes(&attributes, 1);
  if (FAILED(hr))
    return hr;
  hr = attributes->SetUnknown(
      MF_MSE_CALLBACK,
      static_cast<IMFMediaSourceExtensionNotify*>(source_notify.Get()));
  if (FAILED(hr))
    return hr;
  ComPtr<IMFMediaSourceExtension> mse;
  hr = CheckResult("Create the native Media Source Extension",
                   factory->CreateMediaSourceExtension(0, attributes.Get(),
                                                        &mse));
  if (FAILED(hr))
    return hr;

  ComPtr<IMFMediaSource> source;
  CheckResult("Query the native MSE object for IMFMediaSource", mse.As(&source));
  ComPtr<IMFGetService> service;
  CheckResult("Query the native MSE object for IMFGetService", mse.As(&service));
  auto extension = Make<NativeSourceExtension>(ComPtr<IUnknown>(mse));
  if (!extension)
    return E_OUTOFMEMORY;

  ComPtr<IMFMediaEngineClassFactory> engine_factory;
  hr = factory.As(&engine_factory);
  if (FAILED(hr))
    return hr;
  ComPtr<IMFMediaEngine> engine;
  hr = CreateMediaEngine(engine_factory.Get(), engine_notify.Get(),
                         extension.Get(), &engine,
                         static_cast<IMFMediaEngineNeedKeyNotify*>(need_key.Get()),
                         playback_window);
  if (FAILED(hr))
    return hr;
  if (playback_window) {
    hr = CheckResult("Start loading with the browser's default rate of 0.0",
                     engine->SetDefaultPlaybackRate(0.0));
    if (FAILED(hr)) {
      engine->Shutdown();
      return hr;
    }
  }
  BSTR url = SysAllocString(L"MFRendererSrc");
  if (!url) {
    engine->Shutdown();
    return E_OUTOFMEMORY;
  }
  engine->SetPreload(MF_MEDIA_ENGINE_PRELOAD_AUTOMATIC);
  hr = CheckResult("Set native MSE through the Media Engine extension",
                   engine->SetSource(url));
  SysFreeString(url);
  if (SUCCEEDED(hr)) {
    const HANDLE events[] = {source_notify->open(), engine_notify->complete()};
    switch (WaitForMultipleObjects(2, events, FALSE, 5000)) {
      case WAIT_OBJECT_0:
        hr = mse->GetReadyState() == MF_MSE_READY_OPEN ? S_OK : E_UNEXPECTED;
        break;
      case WAIT_OBJECT_0 + 1:
        hr = WaitForVideoMetadata(engine.Get(), *engine_notify.Get());
        if (SUCCEEDED(hr))
          hr = E_UNEXPECTED;
        break;
      default:
        hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        break;
    }
  }
  if (SUCCEEDED(hr) && video && audio) {
    // The encrypted fixture has a separate auxiliary encryption table
    // per fragment. Only inspect its queued ranges without acquiring keys.
    constexpr DWORD kEncryptedSecondFragmentOffset = 2346;
    const DWORD second_fragment_offset =
        encrypted ? kEncryptedSecondFragmentOffset : kSecondFragmentOffset;
    hr = AppendNativeMseTracks(mse.Get(), video, audio, second_fragment_offset);
    if (encrypted) {
      std::printf("Legacy NeedKey metadata length: %lu\n", need_key->size());
      if (engine_notify->event() == MF_MEDIA_ENGINE_EVENT_ERROR)
        CheckResult("Engine status after the encrypted append",
                    WaitForEngineMetadata(engine.Get(), *engine_notify.Get()));
      if (need_key->size() > 0 && hr == HRESULT_FROM_WIN32(ERROR_TIMEOUT)) {
        std::puts("The encrypted append was still pending after NeedKey.");
        hr = S_OK;
      } else if (SUCCEEDED(hr) && need_key->size() == 0) {
        hr = E_UNEXPECTED;
      }
    }
    if (SUCCEEDED(hr) && !encrypted)
      hr = WaitForEngineMetadata(engine.Get(), *engine_notify.Get());
    if (SUCCEEDED(hr) && !encrypted) {
      std::printf("Native MSE engine reports video: %s, audio: %s\n",
                  engine->HasVideo() ? "yes" : "no",
                  engine->HasAudio() ? "yes" : "no");
      if (!engine->HasVideo() || !engine->HasAudio())
        hr = E_UNEXPECTED;
    }
  }
  if (SUCCEEDED(hr) && playback_window)
    hr = VerifyWindowedPlayback(engine.Get(), *engine_notify.Get());
  engine->Shutdown();
  return hr;
}

HRESULT LoadClearAggregateOnMediaEngine(ComPtr<IMFMediaSource> source) {
  ComPtr<IMFMediaEngineClassFactory> factory;
  HRESULT hr = CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr,
                                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
  if (FAILED(hr))
    return hr;

  auto notify = Make<EngineNotify>();
  auto extension = Make<NativeSourceExtension>(ComPtr<IUnknown>(std::move(source)));
  if (!notify || !notify->complete() || !extension)
    return E_OUTOFMEMORY;
  ComPtr<IMFMediaEngine> engine;
  hr = CreateMediaEngine(factory.Get(), notify.Get(), extension.Get(), &engine);
  if (FAILED(hr))
    return hr;
  engine->SetPreload(MF_MEDIA_ENGINE_PRELOAD_AUTOMATIC);
  BSTR url = SysAllocString(L"MFRendererSrc");
  if (!url) {
    engine->Shutdown();
    return E_OUTOFMEMORY;
  }
  hr = engine->SetSource(url);
  SysFreeString(url);
  if (SUCCEEDED(hr))
    hr = WaitForVideoMetadata(engine.Get(), *notify.Get());
  if (SUCCEEDED(hr) && (!engine->HasVideo() || !engine->HasAudio()))
    hr = E_UNEXPECTED;
  engine->Shutdown();
  return hr;
}

HRESULT CheckNativeAggregate(const wchar_t* video_path,
                             const wchar_t* audio_path,
                             bool expect_protected) {
  ComPtr<IMFSourceResolver> resolver;
  HRESULT hr = MFCreateSourceResolver(&resolver);
  if (FAILED(hr))
    return hr;
  ComPtr<IMFMediaSource> video;
  hr = ResolveMp4Source(resolver.Get(), L"rt81-test.mp4", video_path, &video);
  if (FAILED(hr))
    return hr;
  if (expect_protected) {
    hr = CheckResult("Check that the generated encrypted input requires protection",
                     CheckProtectedEnvironment(video.Get()));
    if (hr != S_OK)
      return FAILED(hr) ? hr : E_UNEXPECTED;
  }
  ComPtr<IMFMediaSource> audio;
  hr = ResolveMp4Source(resolver.Get(), L"rt81-test-audio.mp4", audio_path,
                        &audio);
  if (FAILED(hr))
    return hr;

  ComPtr<IMFCollection> collection;
  hr = MFCreateCollection(&collection);
  if (FAILED(hr))
    return hr;
  hr = collection->AddElement(video.Get());
  if (FAILED(hr))
    return hr;
  hr = collection->AddElement(audio.Get());
  if (FAILED(hr))
    return hr;
  ComPtr<IMFMediaSource> aggregate;
  hr = CheckResult("Create a native aggregate source",
                   MFCreateAggregateSource(collection.Get(), &aggregate));
  if (FAILED(hr))
    return hr;

  hr = CheckResult("Inspect the combined audio and video tracks",
                   CheckAudioVideoTracks(aggregate.Get()));
  if (SUCCEEDED(hr)) {
    ComPtr<IMFTrustedInput> trusted_input;
    const HRESULT trusted = CheckResult("Query the aggregate for IMFTrustedInput",
                                        aggregate.As(&trusted_input));
    if (expect_protected) {
      hr = trusted;
      if (SUCCEEDED(hr)) {
        hr = CheckResult("Check that the aggregate still requires protection",
                         CheckProtectedEnvironment(aggregate.Get()));
        if (hr == S_FALSE)
          hr = E_UNEXPECTED;
      }
    } else {
      hr = CheckProtectedEnvironment(aggregate.Get());
      if (hr == S_FALSE) {
        hr = CheckResult("Load the clear aggregate through the Media Engine extension",
                         LoadClearAggregateOnMediaEngine(aggregate));
      } else if (SUCCEEDED(hr)) {
        hr = E_UNEXPECTED;
      }
    }
  }
  aggregate->Shutdown();
  return hr;
}

HRESULT LoadMediaStream(IMFMediaEngine* engine, const wchar_t* filename,
                        const EngineNotify& notify, StreamLength length) {
  ComPtr<IStream> source;
  HRESULT hr = CreateMemoryStream(filename, &source);
  if (FAILED(hr))
    return hr;
  auto staged_source = Make<StagedReadStream>(std::move(source), length);
  if (!staged_source || !staged_source->valid())
    return E_OUTOFMEMORY;
  std::jthread producer(
      [staged_source] { staged_source->ReleaseRemainingData(); });
  ComPtr<IMFByteStream> stream;
  hr = CheckResult("Adapt the native IStream",
                   MFCreateMFByteStreamOnStream(staged_source.Get(), &stream));
  if (FAILED(hr))
    return hr;
  QWORD reported_length = 0;
  const HRESULT length_result = CheckResult(
      "Report the initial byte stream length", stream->GetLength(&reported_length));
  if (SUCCEEDED(length_result))
    std::printf("Initial reported length: %llu\n", reported_length);

  ComPtr<IMFMediaEngineEx> engine_ex;
  hr = engine->QueryInterface(IID_PPV_ARGS(&engine_ex));
  if (FAILED(hr))
    return hr;

  engine->SetPreload(MF_MEDIA_ENGINE_PRELOAD_AUTOMATIC);
  BSTR url = SysAllocString(L"rt81-test.mp4");
  if (!url)
    return E_OUTOFMEMORY;
  hr = CheckResult("Set the Media Engine byte stream",
                   engine_ex->SetSourceFromByteStream(stream.Get(), url));
  SysFreeString(url);
  if (FAILED(hr))
    return hr;

  hr = WaitForVideoMetadata(engine, notify);
  if (FAILED(hr))
    return hr;
  if (!staged_source->delayed_read())
    return E_UNEXPECTED;
  std::puts("The Media Engine completed a delayed read before parsing metadata.");
  return S_OK;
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

HRESULT OpenByteStream(const wchar_t* filename, const wchar_t* store,
                       StreamLength length = StreamLength::kFixed) {
  ComPtr<IMFMediaEngineClassFactory> factory;
  HRESULT hr = CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr,
                                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
  if (FAILED(hr))
    return hr;

  auto notify = Make<EngineNotify>();
  if (!notify || !notify->complete())
    return E_OUTOFMEMORY;
  ComPtr<IMFMediaEngine> engine;
  hr = CreateMediaEngine(factory.Get(), notify.Get(), nullptr, &engine);
  if (FAILED(hr))
    return hr;

  ComPtr<IMFMediaKeys> keys;
  if (store)
    hr = BindPlayReadyKeys(factory.Get(), engine.Get(), store, &keys);
  if (SUCCEEDED(hr)) {
    hr = CheckResult("Read fragmented MP4 from a memory byte stream",
                     LoadMediaStream(engine.Get(), filename, *notify.Get(),
                                     length));
  }
  engine->Shutdown();
  if (keys)
    keys->Shutdown();
  return hr;
}

HRESULT PlayInBrowserOwnedTestWindow(const wchar_t* video, const wchar_t* audio) {
  HWND parent = CreateWindowExW(
      0, L"STATIC", L"Native MSE playback", WS_OVERLAPPEDWINDOW,
      CW_USEDEFAULT, CW_USEDEFAULT, 240, 200, nullptr, nullptr,
      GetModuleHandleW(nullptr), nullptr);
  if (!parent)
    return HRESULT_FROM_WIN32(GetLastError());

  const HWND target = CreateWindowExW(
      0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | WS_DISABLED, 8, 8,
      128, 128, parent, nullptr, GetModuleHandleW(nullptr), nullptr);
  if (!target) {
    const HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
    DestroyWindow(parent);
    return hr;
  }
  ShowWindow(parent, SW_SHOWNOACTIVATE);

  const HRESULT local_result =
      AttachNativeMseToEngine(video, audio, false, target);
  if (FAILED(local_result)) {
    DestroyWindow(parent);
    return local_result;
  }

  wchar_t executable[MAX_PATH];
  const DWORD length =
      GetModuleFileNameW(nullptr, executable, static_cast<DWORD>(MAX_PATH));
  if (!length || length == MAX_PATH) {
    const HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
    DestroyWindow(parent);
    return hr;
  }
  std::wstring command = L"\"" + std::wstring(executable) +
      L"\" --play-external-window-mse \"" + video + L"\" \"" +
      audio + L"\" " + std::to_wstring(reinterpret_cast<UINT_PTR>(target));
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  if (!CreateProcessW(executable, command.data(), nullptr, nullptr, FALSE, 0,
                      nullptr, nullptr, &startup, &process)) {
    const HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
    DestroyWindow(parent);
    return hr;
  }
  CloseHandle(process.hThread);

  HRESULT hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
  const ULONGLONG deadline = GetTickCount64() + 35000;
  while (GetTickCount64() < deadline) {
    const DWORD wait = MsgWaitForMultipleObjectsEx(
        1, &process.hProcess, 50, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    if (wait == WAIT_OBJECT_0) {
      DWORD exit_code = 0;
      hr = GetExitCodeProcess(process.hProcess, &exit_code) && exit_code == 0
               ? S_OK
               : E_FAIL;
      break;
    }
    MSG message;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&message);
      DispatchMessageW(&message);
    }
  }
  if (hr == HRESULT_FROM_WIN32(ERROR_TIMEOUT))
    TerminateProcess(process.hProcess, 1);
  CloseHandle(process.hProcess);
  DestroyWindow(parent);
  return hr;
}

int wmain(int argc, wchar_t** argv) {
  const bool expect_protected =
      argc == 4 && std::wcscmp(argv[1], L"--aggregate-protected") == 0;
  const bool aggregate = expect_protected ||
                         (argc == 4 &&
                          std::wcscmp(argv[1], L"--aggregate-sources") == 0);
  const bool shared_file =
      argc == 4 && std::wcscmp(argv[1], L"--append-shared-file") == 0;
  const bool native_mse_encrypted =
      argc == 4 && std::wcscmp(argv[1], L"--append-encrypted-mse") == 0;
  const bool external_window =
      argc == 5 && std::wcscmp(argv[1], L"--play-external-window-mse") == 0;
  const bool windowed_mse =
      argc == 4 && std::wcscmp(argv[1], L"--play-windowed-mse") == 0;
  const bool native_mse_tracks =
      native_mse_encrypted || windowed_mse ||
      (argc == 4 && std::wcscmp(argv[1], L"--append-native-mse") == 0);
  if (argc != 2 && argc != 3 && !aggregate && !shared_file &&
      !native_mse_tracks && !external_window)
    return 2;
  HRESULT hr = CheckResult("Initialize COM",
                           CoInitializeEx(nullptr, COINIT_MULTITHREADED));
  if (FAILED(hr))
    return 1;
  hr = CheckResult("Start Media Foundation", MFStartup(MF_VERSION));
  if (SUCCEEDED(hr)) {
    if (windowed_mse) {
      hr = CheckResult("Play in an OS child window owned by a separate process",
                       PlayInBrowserOwnedTestWindow(argv[2], argv[3]));
    } else if (external_window) {
      wchar_t* end = nullptr;
      const auto handle = std::wcstoull(argv[4], &end, 10);
      const HWND window = reinterpret_cast<HWND>(static_cast<UINT_PTR>(handle));
      DWORD owning_process = 0;
      if (!end || *end || !std::in_range<UINT_PTR>(handle) ||
          !GetWindowThreadProcessId(window, &owning_process) ||
          owning_process == GetCurrentProcessId()) {
        hr = E_INVALIDARG;
      } else {
        hr = CheckResult("Play in child window owned by the test host",
                         AttachNativeMseToEngine(argv[2], argv[3], false,
                                                 window));
      }
    } else if (native_mse_tracks) {
      if (native_mse_encrypted)
        hr = CheckNativeAggregate(argv[2], argv[3], true);
      if (SUCCEEDED(hr)) {
        hr = CheckResult("Append independent H.264 and AAC tracks to native MSE",
                         AttachNativeMseToEngine(argv[2], argv[3],
                                                 native_mse_encrypted));
      }
    } else if (shared_file) {
      hr = CheckResult("Read fragments from a growing file",
                       ReadSharedFileFragments(argv[2], argv[3]));
      if (hr == MF_E_END_OF_STREAM)
        hr = S_OK;  // The documented file source may stop at its original end.
    } else if (aggregate) {
      hr = CheckNativeAggregate(argv[2], argv[3], expect_protected);
    } else if (argc == 2 && std::wcscmp(argv[1], L"--key-factories") == 0) {
      hr = ProbeKeyFactories();
    } else if (argc == 2 && std::wcscmp(argv[1], L"--attach-native-mse") == 0) {
      hr = CheckResult("Open native MSE on the Media Engine", AttachNativeMseToEngine());
    } else if (argc == 3 && std::wcscmp(argv[1], L"--unknown-length") == 0) {
      hr = OpenByteStream(argv[2], nullptr, StreamLength::kUnknown);
      if (hr == MF_E_BYTESTREAM_UNKNOWN_LENGTH)
        hr = S_OK;
    } else if (argc == 3 &&
               std::wcscmp(argv[1], L"--known-length-fragments") == 0) {
      hr = CheckResult("Read delayed fragments with the final length known",
                       ReadAppendedFragments(argv[2], StreamLength::kFixed));
    } else if (argc == 3 && std::wcscmp(argv[1], L"--append-fragments") == 0) {
      hr = CheckResult("Read samples from both the initial and appended fragments",
                       ReadAppendedFragments(argv[2], StreamLength::kGrowing));
      if (hr == E_UNEXPECTED)
        hr = S_OK;  // The file source may reject this streamed presentation.
    } else if (argc == 3 && std::wcscmp(argv[1], L"--growing-length") == 0) {
      hr = OpenByteStream(argv[2], nullptr, StreamLength::kGrowing);
    } else {
      hr = OpenByteStream(argv[1], argc == 3 ? argv[2] : nullptr);
    }
    MFShutdown();
  }
  CoUninitialize();
  return FAILED(hr) ? 1 : 0;
}
