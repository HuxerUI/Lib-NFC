#include "nfc_platform.h"

#if !defined(__ANDROID__) && !defined(__EMSCRIPTEN__)
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winscard.h>
#define HUXERUI_NFC_PCSC
#elif defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_OSX
#include <PCSC/winscard.h>
#include <dlfcn.h>
#define HUXERUI_NFC_PCSC
#endif
#elif defined(__linux__) && __has_include(<PCSC/winscard.h>) && __has_include(<pcsclite.h>)
#include <PCSC/winscard.h>
#include <dlfcn.h>
#define HUXERUI_NFC_PCSC
#endif
#endif

#if defined(HUXERUI_NFC_PCSC)
#include <algorithm>
#include <cctype>
#include <stop_token>

namespace huxerui::nfc::detail {
namespace {

#if defined(_WIN32)
using ReaderChar = wchar_t;
#define NFC_LIST SCardListReadersW
#define NFC_CONNECT SCardConnectW
#define NFC_CHANGE SCardGetStatusChangeW
using ReaderState = SCARD_READERSTATEW;
#else
using ReaderChar = char;
#define NFC_LIST SCardListReaders
#define NFC_CONNECT SCardConnect
#define NFC_CHANGE SCardGetStatusChange
using ReaderState = SCARD_READERSTATE;
#endif
using ReaderName = std::basic_string<ReaderChar>;
using PcscSize = decltype(ReaderState{}.dwCurrentState);
using PcscStatus = decltype(SCardReleaseContext(SCARDCONTEXT{}));

#define NFC_SYMBOL_TEXT_IMPL(symbol) #symbol
#define NFC_SYMBOL_TEXT(symbol) NFC_SYMBOL_TEXT_IMPL(symbol)

struct Pcsc {
#if defined(_WIN32)
  HMODULE library = LoadLibraryExW(L"winscard.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
#else
#if defined(__APPLE__)
  void* library = dlopen("/System/Library/Frameworks/PCSC.framework/PCSC", RTLD_LOCAL | RTLD_LAZY);
#else
  void* library = dlopen("libpcsclite.so.1", RTLD_LOCAL | RTLD_LAZY);
#endif
#endif

  template<class T> T Load(const char* name) const {
    if (!library) return nullptr;
#if defined(_WIN32)
    return reinterpret_cast<T>(GetProcAddress(library, name));
#else
    return reinterpret_cast<T>(dlsym(library, name));
#endif
  }

  decltype(&SCardEstablishContext) establish = Load<decltype(establish)>("SCardEstablishContext");
  decltype(&SCardReleaseContext) release = Load<decltype(release)>("SCardReleaseContext");
  decltype(&NFC_LIST) list = Load<decltype(list)>(NFC_SYMBOL_TEXT(NFC_LIST));
  decltype(&NFC_CONNECT) connect = Load<decltype(connect)>(NFC_SYMBOL_TEXT(NFC_CONNECT));
  decltype(&NFC_CHANGE) change = Load<decltype(change)>(NFC_SYMBOL_TEXT(NFC_CHANGE));
  decltype(&SCardDisconnect) disconnect = Load<decltype(disconnect)>("SCardDisconnect");
  decltype(&SCardTransmit) transmit = Load<decltype(transmit)>("SCardTransmit");

  bool Available() const { return establish && release && list && connect && change && disconnect && transmit; }
};

const Pcsc& Api() {
  static const Pcsc api;
  return api;
}

std::string DisplayName(const ReaderName& name) {
#if defined(_WIN32)
  const int needed = WideCharToMultiByte(CP_UTF8, 0, name.data(), static_cast<int>(name.size()),
                                         nullptr, 0, nullptr, nullptr);
  std::string text(needed, '\0');
  WideCharToMultiByte(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), text.data(), needed, nullptr, nullptr);
  return text;
#else
  return name;
#endif
}

bool IsContactless(std::string name) {
  std::ranges::transform(name, name.begin(), [](unsigned char c) { return std::tolower(c); });
  if (name.find(" sam") != std::string::npos || name.find("-sam") != std::string::npos) return false;
  constexpr std::string_view indicators[] = {
      "contactless", "picc", "acr122", "acr125", "acr1552", "omnikey 5022", "omnikey 5023",
      "utrust 3700", "utrust 4701 cl",
  };
  return std::ranges::any_of(indicators, [&](auto pattern) { return name.find(pattern) != std::string::npos; });
}

constexpr std::uint32_t CodeBits(auto status) { return static_cast<std::uint32_t>(status); }

NfcError PcscError(PcscStatus status, bool may_change = false) {
  ErrorCode code = ErrorCode::IoError;
  switch (CodeBits(status)) {
    case CodeBits(SCARD_E_NO_SERVICE):
    case CodeBits(SCARD_E_SERVICE_STOPPED): code = ErrorCode::Unavailable; break;
    case CodeBits(SCARD_E_UNKNOWN_READER):
    case CodeBits(SCARD_E_READER_UNAVAILABLE): code = ErrorCode::ReaderDisconnected; break;
    case CodeBits(SCARD_E_NO_SMARTCARD):
    case CodeBits(SCARD_W_REMOVED_CARD): code = ErrorCode::TagLost; break;
    case CodeBits(SCARD_W_RESET_CARD):
    case CodeBits(SCARD_W_UNPOWERED_CARD): code = ErrorCode::TagReset; break;
    case CodeBits(SCARD_E_SHARING_VIOLATION): code = ErrorCode::Busy; break;
    case CodeBits(SCARD_E_TIMEOUT): code = ErrorCode::TimedOut; break;
    case CodeBits(SCARD_E_CANCELLED): code = ErrorCode::SessionClosed; break;
    default: break;
  }
  return Error(code, "PC/SC returned " + std::to_string(CodeBits(status)) + ".", may_change);
}

struct Context {
  SCARDCONTEXT value{};
  ~Context() { if (value) Api().release(value); }
};

struct Card {
  std::shared_ptr<Context> context;
  ReaderId reader;
  SCARDHANDLE handle{};
  PcscSize protocol{};
  ~Card() { if (handle) Api().disconnect(handle, SCARD_LEAVE_CARD); }

  NfcResult<Bytes> Send(std::span<const std::byte> data, bool may_change) const {
    SCARD_IO_REQUEST pci{protocol, sizeof(SCARD_IO_REQUEST)};
    Bytes response(65538);
    PcscSize size = static_cast<PcscSize>(response.size());
    const auto result = Api().transmit(handle, &pci, reinterpret_cast<const unsigned char*>(data.data()),
                                       static_cast<PcscSize>(data.size()), nullptr,
                                       reinterpret_cast<unsigned char*>(response.data()), &size);
    if (result != SCARD_S_SUCCESS) return NfcResult<Bytes>::Failure(PcscError(result, may_change));
    if (size > response.size()) return Failure<Bytes>(ErrorCode::IoError, "Invalid PC/SC response length.");
    response.resize(size);
    return NfcResult<Bytes>::Success(std::move(response));
  }
};

using Listed = std::vector<ReaderName>;

NfcResult<std::shared_ptr<Context>> OpenContext() {
  if (!Api().Available()) return Failure<std::shared_ptr<Context>>(ErrorCode::Unavailable, "PC/SC is unavailable.");
  auto context = std::make_shared<Context>();
  const auto result = Api().establish(SCARD_SCOPE_USER, nullptr, nullptr, &context->value);
  if (result != SCARD_S_SUCCESS) return NfcResult<std::shared_ptr<Context>>::Failure(PcscError(result));
  return NfcResult<std::shared_ptr<Context>>::Success(std::move(context));
}

NfcResult<Listed> List(const Context& context) {
  PcscSize size = 0;
  auto status = Api().list(context.value, nullptr, nullptr, &size);
  if (CodeBits(status) == CodeBits(SCARD_E_NO_READERS_AVAILABLE) || (status == SCARD_S_SUCCESS && !size)) {
    return NfcResult<Listed>::Success({});
  }
  if (status != SCARD_S_SUCCESS) return NfcResult<Listed>::Failure(PcscError(status));
  ReaderName names(size, ReaderChar{});
  status = Api().list(context.value, nullptr, names.data(), &size);
  if (CodeBits(status) == CodeBits(SCARD_E_NO_READERS_AVAILABLE)) return NfcResult<Listed>::Success({});
  if (status != SCARD_S_SUCCESS) return NfcResult<Listed>::Failure(PcscError(status));
  Listed result;
  for (std::size_t offset = 0; offset < names.size() && names[offset];) {
    auto end = names.find(ReaderChar{}, offset);
    if (end == ReaderName::npos) break;
    auto name = names.substr(offset, end - offset);
    if (IsContactless(DisplayName(name))) result.push_back(std::move(name));
    offset = end + 1;
  }
  return NfcResult<Listed>::Success(std::move(result));
}

std::vector<Feature> Features() {
  return {Feature::TagDiscovery, Feature::Iso7816, Feature::NdefStatus, Feature::NdefRead, Feature::NdefWrite};
}

NfcResult<std::shared_ptr<Card>> DiscoverCard(const ReaderOptions& options, std::stop_token stop) {
  auto opened = OpenContext();
  if (!opened.Succeeded()) return NfcResult<std::shared_ptr<Card>>::Failure(opened.Error());
  auto context = std::move(opened).Value();
  auto listed = List(*context);
  if (!listed.Succeeded()) return NfcResult<std::shared_ptr<Card>>::Failure(listed.Error());
  auto& readers = listed.Value();
  const auto reader = std::ranges::find_if(readers, [&](const ReaderName& name) {
    return !options.reader || options.reader->value == DisplayName(name);
  });
  if (reader == readers.end()) {
    return Failure<std::shared_ptr<Card>>(options.reader ? ErrorCode::ReaderDisconnected : ErrorCode::Unavailable,
                                          "No matching contactless PC/SC reader is present.");
  }
  ReaderState state{};
  state.szReader = reader->c_str();
  state.dwCurrentState = SCARD_STATE_UNAWARE;
  for (;;) {
    if (stop.stop_requested()) return Failure<std::shared_ptr<Card>>(ErrorCode::SessionClosed, "Discovery was canceled.");
    const auto changed = Api().change(context->value, 150, &state, 1);
    if (CodeBits(changed) == CodeBits(SCARD_E_TIMEOUT)) continue;
    if (changed != SCARD_S_SUCCESS) return NfcResult<std::shared_ptr<Card>>::Failure(PcscError(changed));
    if (state.dwEventState & (SCARD_STATE_UNKNOWN | SCARD_STATE_UNAVAILABLE)) {
      return Failure<std::shared_ptr<Card>>(ErrorCode::ReaderDisconnected, "The PC/SC reader disconnected.");
    }
    if (state.dwEventState & SCARD_STATE_PRESENT) {
      auto card = std::make_shared<Card>();
      card->context = context;
      const auto connected = Api().connect(context->value, reader->c_str(), SCARD_SHARE_EXCLUSIVE,
                                            SCARD_PROTOCOL_T0 | SCARD_PROTOCOL_T1, &card->handle, &card->protocol);
      if (connected == SCARD_S_SUCCESS) {
        card->reader = ReaderId{DisplayName(*reader)};
        return NfcResult<std::shared_ptr<Card>>::Success(std::move(card));
      }
      if (CodeBits(connected) != CodeBits(SCARD_E_NO_SMARTCARD)) return NfcResult<std::shared_ptr<Card>>::Failure(PcscError(connected));
    }
    state.dwCurrentState = state.dwEventState;
  }
}

Bytes Command(std::initializer_list<unsigned> values) {
  Bytes result;
  result.reserve(values.size());
  for (unsigned value : values) result.push_back(std::byte(value & 0xFF));
  return result;
}

unsigned Byte(std::byte value) { return std::to_integer<unsigned>(value); }
unsigned Word(std::span<const std::byte> bytes, std::size_t i) {
  return (Byte(bytes[i]) << 8) | Byte(bytes[i + 1]);
}

NfcResult<Bytes> SendForData(const Card& card, Bytes command, bool writing = false) {
  auto bytes = card.Send(command, writing);
  if (!bytes.Succeeded()) return bytes;
  auto apdu = DecodeApdu(std::move(bytes).Value());
  if (!apdu.Succeeded()) {
    apdu.Error().effect_unknown = writing;
    return NfcResult<Bytes>::Failure(apdu.Error());
  }
  auto value = std::move(apdu).Value();
  unsigned status = (unsigned(value.sw1) << 8) | value.sw2;
  if (status == 0x9000) return NfcResult<Bytes>::Success(std::move(value.data));
  return NfcResult<Bytes>::Failure(Error(status == 0x6A82 ? ErrorCode::NotNdefFormatted : ErrorCode::TagRejected,
                                           "The Type 4 tag rejected a command (status " + std::to_string(status) + ").",
                                           writing));
}

struct Mapping {
  unsigned file_id;
  unsigned capacity;
  unsigned max_read;
  unsigned max_write;
  bool readable;
  bool writable;
};

NfcResult<Mapping> SelectNdef(const Card& card) {
  auto application = SendForData(card, Command({0, 0xA4, 4, 0, 7, 0xD2, 0x76, 0, 0, 0x85, 1, 1, 0}));
  if (!application.Succeeded()) return NfcResult<Mapping>::Failure(application.Error());
  auto cc = SendForData(card, Command({0, 0xA4, 0, 0x0C, 2, 0xE1, 3}));
  if (!cc.Succeeded()) return NfcResult<Mapping>::Failure(cc.Error());
  auto data = SendForData(card, Command({0, 0xB0, 0, 0, 15}));
  if (!data.Succeeded()) return NfcResult<Mapping>::Failure(data.Error());
  const auto& bytes = data.Value();
  if (bytes.size() != 15 || Word(bytes, 0) < 15 || (Byte(bytes[2]) >> 4) != 2 ||
      Byte(bytes[7]) != 0x04 || Byte(bytes[8]) != 6 || Word(bytes, 11) < 2 ||
      Word(bytes, 11) > 0x8000 || Word(bytes, 3) < 15 || Word(bytes, 5) < 2) {
    return Failure<Mapping>(ErrorCode::Unsupported, "Expected a short-offset NFC Forum Type 4 NDEF mapping.");
  }
  const auto id = Word(bytes, 9);
  return NfcResult<Mapping>::Success({id, Word(bytes, 11) - 2, std::min(Word(bytes, 3), 256u),
                                     std::min(Word(bytes, 5), 255u), bytes[13] == std::byte{0},
                                     bytes[14] == std::byte{0}});
}

NfcResult<Response> RunNdef(const Card& card, const Request& request, std::stop_token stop) {
  auto selected = SelectNdef(card);
  if (!selected.Succeeded()) {
    if (request.kind == RequestKind::Status && selected.Error().code == ErrorCode::NotNdefFormatted) {
      return NfcResult<Response>::Success(NdefStatus{NdefFormat::Unknown, {}, {}});
    }
    return NfcResult<Response>::Failure(selected.Error());
  }
  const auto& map = selected.Value();
  if (request.kind == RequestKind::Status) {
    return NfcResult<Response>::Success(NdefStatus{NdefFormat::Formatted, map.writable, map.capacity});
  }
  bool writing = request.kind == RequestKind::WriteNdef;
  if (writing && !map.writable) return Failure<Response>(ErrorCode::ReadOnly, "The NDEF file is read-only.");
  if (!writing && !map.readable) return Failure<Response>(ErrorCode::PermissionDenied, "The NDEF file is protected.");
  if (writing && request.data.size() > map.capacity) {
    return Failure<Response>(ErrorCode::CapacityExceeded, "The NDEF message is larger than the tag capacity.");
  }
  auto file = SendForData(card, Command({0, 0xA4, 0, 0x0C, 2, map.file_id >> 8, map.file_id}));
  if (!file.Succeeded()) return NfcResult<Response>::Failure(file.Error());
  if (!writing) {
    auto size = SendForData(card, Command({0, 0xB0, 0, 0, 2}));
    if (!size.Succeeded()) return NfcResult<Response>::Failure(size.Error());
    if (size.Value().size() != 2 || Word(size.Value(), 0) > map.capacity) {
      return Failure<Response>(ErrorCode::InvalidNdef, "Invalid Type 4 NDEF length.");
    }
    const auto length = Word(size.Value(), 0);
    Bytes message;
    message.reserve(length);
    while (message.size() < length && !stop.stop_requested()) {
      auto offset = static_cast<unsigned>(message.size() + 2);
      auto count = std::min(length - static_cast<unsigned>(message.size()), map.max_read);
      auto portion = SendForData(card, Command({0, 0xB0, offset >> 8, offset, count}));
      if (!portion.Succeeded()) return NfcResult<Response>::Failure(portion.Error());
      if (portion.Value().size() != count) return Failure<Response>(ErrorCode::IoError, "Short Type 4 NDEF read.");
      message.insert(message.end(), portion.Value().begin(), portion.Value().end());
    }
    if (stop.stop_requested()) return Failure<Response>(ErrorCode::SessionClosed, "The tag read was canceled.");
    return NfcResult<Response>::Success(std::move(message));
  }
  auto update = [&](unsigned offset, std::span<const std::byte> data) {
    auto command = Command({0, 0xD6, offset >> 8, offset, static_cast<unsigned>(data.size())});
    command.insert(command.end(), data.begin(), data.end());
    return SendForData(card, std::move(command), true);
  };
  if (stop.stop_requested()) return Failure<Response>(ErrorCode::SessionClosed, "The tag write was canceled.");
  auto cleared = update(0, Command({0, 0}));
  if (!cleared.Succeeded()) return NfcResult<Response>::Failure(cleared.Error());
  for (unsigned offset = 0; offset < request.data.size() && !stop.stop_requested();) {
    auto count = std::min(static_cast<unsigned>(request.data.size()) - offset, map.max_write);
    auto written = update(offset + 2, std::span(request.data).subspan(offset, count));
    if (!written.Succeeded()) return NfcResult<Response>::Failure(written.Error());
    offset += count;
  }
  if (stop.stop_requested()) {
    return NfcResult<Response>::Failure(Error(ErrorCode::SessionClosed, "The tag write was canceled.", true));
  }
  const auto length = static_cast<unsigned>(request.data.size());
  auto committed = update(0, Command({length >> 8, length}));
  if (!committed.Succeeded()) return NfcResult<Response>::Failure(committed.Error());
  return NfcResult<Response>::Success(std::monostate{});
}

class PcscTag final : public PlatformTag, public std::enable_shared_from_this<PcscTag> {
public:
  PcscTag(std::shared_ptr<Card> card, ReaderMode mode, TaskScope tasks, std::function<void(NfcError)> lost)
      : card_(std::move(card)), mode_(mode), tasks_(std::move(tasks)), lost_(std::move(lost)) {}

  TagInfo Info() const override {
    if (mode_ == ReaderMode::Iso7816) return {{Feature::Iso7816}, {}, {}, {}};
    return {{Feature::NdefStatus, Feature::NdefRead, Feature::NdefWrite}, {}, {}, {}};
  }

  Cancel Execute(Request request, Completion<Response> complete) override {
    auto stop = std::make_shared<std::stop_source>();
    stop_ = stop;
    (void)tasks_.Launch(Work(shared_from_this(), std::move(request), std::move(complete), stop));
    return [stop] { stop->request_stop(); };
  }

  void Close() noexcept override {
    if (closing_) return;
    closing_ = true;
    if (stop_) stop_->request_stop();
    else Drain();
  }

  void OnDrained(std::function<void()> ready) {
    if (closed_) ready();
    else done_ = std::move(ready);
  }

  bool Drained() const { return closed_; }

private:
  static Task<void> Work(std::shared_ptr<PcscTag> tag, Request request, Completion<Response> complete,
                         std::shared_ptr<std::stop_source> stop) {
    auto result = co_await RunWorker([card = tag->card_, request = std::move(request), stop] {
      if (stop->stop_requested()) return Failure<Response>(ErrorCode::SessionClosed, "The NFC request was canceled.");
      if (request.kind == RequestKind::Apdu) {
        auto bytes = card->Send(request.data, true);
        if (!bytes.Succeeded()) return NfcResult<Response>::Failure(bytes.Error());
        return NfcResult<Response>::Success(std::move(bytes).Value());
      }
      return RunNdef(*card, request, stop->get_token());
    });
    tag->stop_.reset();
    const auto lost = !result.Succeeded() && result.Error().code == ErrorCode::ReaderDisconnected
                          ? std::optional(result.Error()) : std::nullopt;
    complete(std::move(result));
    if (tag->closing_) tag->Drain();
    if (lost) tag->lost_(*lost);
  }

  static Task<void> Disconnect(std::shared_ptr<PcscTag> tag, std::shared_ptr<Card> card) {
    co_await RunWorker([card = std::move(card)]() mutable { card.reset(); });
    tag->closed_ = true;
    if (auto done = std::exchange(tag->done_, {})) done();
  }

  void Drain() noexcept {
    if (!card_) return;
    try {
      (void)tasks_.Launch(Disconnect(shared_from_this(), std::exchange(card_, {})));
    } catch (...) {
      card_.reset();
      closed_ = true;
      if (auto done = std::exchange(done_, {})) done();
    }
  }

  std::shared_ptr<Card> card_;
  ReaderMode mode_;
  TaskScope tasks_;
  std::function<void(NfcError)> lost_;
  std::shared_ptr<std::stop_source> stop_;
  std::function<void()> done_;
  bool closing_ = false;
  bool closed_ = false;
};

class PcscReader final : public PlatformReader, public std::enable_shared_from_this<PcscReader> {
public:
  PcscReader(ReaderOptions options, TaskScope tasks) : options_(std::move(options)), tasks_(std::move(tasks)) {}

  Cancel Discover(Completion<std::shared_ptr<PlatformTag>> complete) override {
    if (searching_ || (tag_ && !tag_->Drained())) {
      complete(Failure<std::shared_ptr<PlatformTag>>(ErrorCode::Busy, "The previous tag connection is releasing."));
      return {};
    }
    searching_ = std::make_shared<std::stop_source>();
    (void)tasks_.Launch(Search(shared_from_this(), std::move(complete), searching_));
    return [stop = searching_] { stop->request_stop(); };
  }

  void Close(std::function<void()> released) noexcept override {
    released_ = std::move(released);
    if (searching_) searching_->request_stop();
    if (tag_) {
      tag_->Close();
      tag_->OnDrained([weak = weak_from_this()] { if (auto reader = weak.lock()) reader->FinishClose(); });
    }
    FinishClose();
  }

  void OnClosed(std::function<void(NfcError)> handler) override { closed_ = std::move(handler); }

private:
  static Task<void> Search(std::shared_ptr<PcscReader> reader, Completion<std::shared_ptr<PlatformTag>> complete,
                           std::shared_ptr<std::stop_source> stop) {
    auto found = co_await RunWorker([options = reader->options_, stop] {
      return DiscoverCard(options, stop->get_token());
    });
    reader->searching_.reset();
    if (!found.Succeeded()) {
      complete(NfcResult<std::shared_ptr<PlatformTag>>::Failure(found.Error()));
      reader->FinishClose();
      co_return;
    }
    reader->options_.reader = found.Value()->reader;
    auto weak = reader->weak_from_this();
    reader->tag_ = std::make_shared<PcscTag>(std::move(found).Value(), reader->options_.mode, reader->tasks_,
        [weak](NfcError error) {
          if (auto self = weak.lock(); self && self->closed_) self->closed_(std::move(error));
        });
    if (stop->stop_requested()) {
      reader->tag_->Close();
      reader->tag_->OnDrained([weak] { if (auto self = weak.lock()) self->FinishClose(); });
    } else {
      complete(NfcResult<std::shared_ptr<PlatformTag>>::Success(reader->tag_));
    }
    reader->FinishClose();
  }

  void FinishClose() {
    if (released_ && !searching_ && (!tag_ || tag_->Drained())) std::exchange(released_, {})();
  }

  ReaderOptions options_;
  TaskScope tasks_;
  std::shared_ptr<PcscTag> tag_;
  std::shared_ptr<std::stop_source> searching_;
  std::function<void()> released_;
  std::function<void(NfcError)> closed_;
};

} // namespace

void InstallPlatformReader(ApplicationContext&) {}

Task<NfcResult<std::vector<ReaderInfo>>> EnumeratePlatformReaders() {
  co_return co_await RunWorker([]() -> NfcResult<std::vector<ReaderInfo>> {
    auto context = OpenContext();
    if (!context.Succeeded()) return NfcResult<std::vector<ReaderInfo>>::Failure(context.Error());
    auto names = List(*context.Value());
    if (!names.Succeeded()) return NfcResult<std::vector<ReaderInfo>>::Failure(names.Error());
    std::vector<ReaderInfo> info;
    for (const auto& name : names.Value()) {
      auto display = DisplayName(name);
      info.push_back({ReaderId{display}, display, ReaderKind::Unknown, Availability::Ready, Features()});
    }
    return NfcResult<std::vector<ReaderInfo>>::Success(std::move(info));
  });
}

NfcResult<std::shared_ptr<PlatformReader>> OpenPlatformReader(const ReaderOptions& options) {
  if (options.mode == ReaderMode::Iso15693) {
    return Failure<std::shared_ptr<PlatformReader>>(ErrorCode::Unsupported, "This PC/SC adapter has no ISO 15693 mapping.");
  }
  if (!Api().Available()) return Failure<std::shared_ptr<PlatformReader>>(ErrorCode::Unavailable, "PC/SC is unavailable.");
  return NfcResult<std::shared_ptr<PlatformReader>>::Success(std::make_shared<PcscReader>(options, UseApplicationTaskScope()));
}

} // namespace nfc::detail
#elif defined(__linux__) && !defined(__ANDROID__) && !defined(__EMSCRIPTEN__)
namespace huxerui::nfc::detail {
void InstallPlatformReader(ApplicationContext&) {}
Task<NfcResult<std::vector<ReaderInfo>>> EnumeratePlatformReaders() {
  co_return Failure<std::vector<ReaderInfo>>(ErrorCode::NotConfigured, "Build with the pcsc-lite development headers.");
}
NfcResult<std::shared_ptr<PlatformReader>> OpenPlatformReader(const ReaderOptions&) {
  return Failure<std::shared_ptr<PlatformReader>>(ErrorCode::NotConfigured, "Build with the pcsc-lite development headers.");
}
} // namespace nfc::detail
#endif
