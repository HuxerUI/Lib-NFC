#include "nfc_platform.h"

#include <algorithm>
#include <chrono>
#include <list>
#include <mutex>
#include <unordered_set>

namespace huxerui::nfc::detail {
namespace {

using namespace std::chrono_literals;

struct InstalledReader {
  std::weak_ptr<ReaderSessionImpl> session;
};

struct Reservations {
  std::mutex mutex;
  std::unordered_set<std::string> keys;
};

Reservations& ActiveReaders() {
  static Reservations readers;
  return readers;
}

template<class T>
struct Pending {
  explicit Pending(CallbackCompletion<NfcResult<T>> completion) : complete(std::move(completion)) {}
  CallbackCompletion<NfcResult<T>> complete;
  Cancel cancel;

  void Fail(NfcError error) {
    if (cancel) std::exchange(cancel, {})();
    complete.Complete(NfcResult<T>::Failure(std::move(error)));
  }
};

} // namespace

std::shared_ptr<ReaderReservation> ReserveReader(std::string key) {
  auto& readers = ActiveReaders();
  std::lock_guard lock(readers.mutex);
  if (!readers.keys.insert(key).second) return {};
  return std::make_shared<ReaderReservation>(std::move(key));
}

ReaderReservation::~ReaderReservation() {
  auto& readers = ActiveReaders();
  std::lock_guard lock(readers.mutex);
  readers.keys.erase(key);
}

std::optional<NfcError> WindowError(const WindowHandle& window) {
  if (!window.IsOpen()) return Error(ErrorCode::SessionClosed, "The original window closed.");
  if (window.LifecycleState() == WindowLifecycleState::Background) {
    return Error(ErrorCode::Backgrounded, "The original window left the foreground.");
  }
  return std::nullopt;
}

bool HasFeature(const std::vector<Feature>& features, Feature feature) {
  return std::ranges::find(features, feature) != features.end();
}

struct TagLease : std::enable_shared_from_this<TagLease> {
  std::shared_ptr<PlatformTag> platform;
  TagInfo info;
  std::optional<NfcError> closed;
  std::shared_ptr<Pending<Response>> request;
  bool may_change_tag = false;

  void Close(NfcError error) noexcept {
    if (closed) return;
    closed = error;
    if (auto pending = std::exchange(request, {})) {
      error.effect_unknown = may_change_tag;
      pending->Fail(std::move(error));
    }
    platform->Close();
  }
};

struct ReaderSessionImpl : std::enable_shared_from_this<ReaderSessionImpl> {
  std::shared_ptr<PlatformReader> platform;
  std::shared_ptr<ReaderReservation> reservation;
  std::weak_ptr<TagLease> tag;
  std::shared_ptr<Pending<Tag>> discovery;
  std::list<CallbackCompletion<void>> release_observers;
  std::optional<NfcError> closed;
  bool released = false;
  TaskHandle monitor;

  ~ReaderSessionImpl() {
    if (platform) Close(Error(ErrorCode::SessionClosed, "The reader session closed."));
  }

  void Close(NfcError error) noexcept {
    if (closed) return;
    closed = error;
    monitor.Cancel();
    if (auto pending = std::exchange(discovery, {})) pending->Fail(error);
    if (auto active_tag = tag.lock()) active_tag->Close(std::move(error));

    auto platform_keepalive = platform;
    platform->Close([weak = weak_from_this(), keepalive = std::move(platform_keepalive),
                     reservation = std::move(reservation)]() mutable {
      reservation.reset();
      if (auto state = weak.lock()) {
        state->released = true;
        for (auto& observer : std::exchange(state->release_observers, {})) {
          observer.Complete();
        }
      }
      keepalive.reset();
    });
  }

  void Accept(const std::shared_ptr<Pending<Tag>>& pending, NfcResult<std::shared_ptr<PlatformTag>> result) {
    if (discovery != pending) {
      if (result.Succeeded()) result.Value()->Close();
      return;
    }
    discovery.reset();
    if (!result.Succeeded()) {
      const auto code = result.Error().code;
      if (code == ErrorCode::ReaderDisconnected || code == ErrorCode::Disabled ||
          code == ErrorCode::Backgrounded || code == ErrorCode::UserCanceled || code == ErrorCode::SessionClosed) {
        Close(result.Error());
      }
      pending->complete.Complete(NfcResult<Tag>::Failure(result.Error()));
      return;
    }
    auto acquired = std::make_shared<TagLease>();
    acquired->platform = std::move(result).Value();
    acquired->info = acquired->platform->Info();
    tag = acquired;
    pending->complete.Complete(NfcResult<Tag>::Success(Tag(std::move(acquired))));
  }
};

namespace {

Task<void> MonitorWindow(std::weak_ptr<ReaderSessionImpl> weak, WindowHandle window) {
  for (;;) {
    auto state = weak.lock();
    if (!state || state->closed) co_return;
    if (auto error = WindowError(window)) {
      state->Close(std::move(*error));
      co_return;
    }
    state.reset();
    co_await Delay(100ms);
  }
}

Task<NfcResult<Response>> Execute(std::shared_ptr<TagLease> tag, Request request, Feature feature) {
  return AwaitCallback<NfcResult<Response>>(
      [tag = std::move(tag), request = std::move(request), feature](auto complete) mutable -> Cancel {
        if (!tag || tag->closed) {
          complete.Complete(tag ? NfcResult<Response>::Failure(*tag->closed)
                                : Failure<Response>(ErrorCode::SessionClosed, "The tag lease closed."));
          return {};
        }
        if (!HasFeature(tag->info.features, feature)) {
          complete.Complete(Failure<Response>(ErrorCode::Unsupported, "The tag does not expose this operation."));
          return {};
        }
        if (tag->request) {
          complete.Complete(Failure<Response>(ErrorCode::Busy, "The tag already has a pending request."));
          return {};
        }
        const bool may_change = request.kind == RequestKind::WriteNdef || request.kind == RequestKind::Apdu ||
                                request.kind == RequestKind::WriteBlock;
        auto pending = std::make_shared<Pending<Response>>(complete);
        tag->request = pending;
        tag->may_change_tag = may_change;
        try {
          pending->cancel = tag->platform->Execute(std::move(request),
              [weak = tag->weak_from_this(), pending](NfcResult<Response> result) mutable {
                auto state = weak.lock();
                if (!state || state->request != pending) return;
                state->request.reset();
                pending->cancel = {};
                if (!result.Succeeded()) {
                  switch (result.Error().code) {
                    case ErrorCode::TagLost:
                    case ErrorCode::TagReset:
                    case ErrorCode::ReaderDisconnected:
                    case ErrorCode::SessionClosed:
                      state->Close(result.Error());
                      break;
                    default:
                      break;
                  }
                }
                pending->complete.Complete(std::move(result));
              });
        } catch (...) {
          tag->request.reset();
          complete.Fail(std::current_exception());
          return {};
        }
        return [tag, pending] {
          if (tag->request == pending) tag->Close(Error(ErrorCode::SessionClosed, "The tag request was canceled."));
        };
      });
}

template<class T>
NfcResult<T> ReadResponse(NfcResult<Response> result) {
  if (!result.Succeeded()) return NfcResult<T>::Failure(result.Error());
  if (auto* value = std::get_if<T>(&result.Value())) return NfcResult<T>::Success(std::move(*value));
  return Failure<T>(ErrorCode::IoError, "Invalid platform NFC response.");
}

Task<NfcResult<NdefStatus>> Status(std::shared_ptr<TagLease> tag) {
  co_return ReadResponse<NdefStatus>(co_await Execute(std::move(tag), {RequestKind::Status, {}}, Feature::NdefStatus));
}

Task<NfcResult<std::optional<NdefMessage>>> Read(std::shared_ptr<TagLease> tag) {
  using ReadResult = NfcResult<std::optional<NdefMessage>>;
  auto bytes = ReadResponse<Bytes>(co_await Execute(std::move(tag), {RequestKind::ReadNdef, {}}, Feature::NdefRead));
  if (!bytes.Succeeded()) co_return ReadResult::Failure(bytes.Error());
  if (bytes.Value().empty()) co_return ReadResult::Success(std::nullopt);
  auto message = DecodeNdef(bytes.Value());
  if (!message.Succeeded()) co_return ReadResult::Failure(message.Error());
  co_return ReadResult::Success(std::move(message).Value());
}

Task<NfcResult<void>> Write(std::shared_ptr<TagLease> tag, NdefMessage message) {
  auto bytes = EncodeNdef(message);
  if (!bytes.Succeeded()) co_return NfcResult<void>::Failure(bytes.Error());
  auto result = co_await Execute(std::move(tag), {RequestKind::WriteNdef, std::move(bytes).Value()}, Feature::NdefWrite);
  if (!result.Succeeded()) co_return NfcResult<void>::Failure(result.Error());
  co_return NfcResult<void>::Success();
}

Task<NfcResult<ApduResponse>> Apdu(std::shared_ptr<TagLease> tag, Bytes command) {
  if (!IsCommandApdu(command)) co_return Failure<ApduResponse>(ErrorCode::InvalidArgument, "Malformed command APDU.");
  if (tag && ((tag->info.max_apdu_command_bytes && command.size() > *tag->info.max_apdu_command_bytes) ||
              (tag->info.extended_apdu == false && IsExtendedApdu(command)))) {
    co_return Failure<ApduResponse>(ErrorCode::Unsupported, "The APDU exceeds the connection's limits.");
  }
  auto bytes = ReadResponse<Bytes>(
      co_await Execute(std::move(tag), {RequestKind::Apdu, std::move(command)}, Feature::Iso7816));
  if (!bytes.Succeeded()) co_return NfcResult<ApduResponse>::Failure(bytes.Error());
  auto response = DecodeApdu(std::move(bytes).Value());
  if (!response.Succeeded()) response.Error().effect_unknown = true;
  co_return response;
}

Task<NfcResult<Bytes>> ReadBlock(std::shared_ptr<TagLease> tag, std::uint16_t block) {
  co_return ReadResponse<Bytes>(
      co_await Execute(std::move(tag), {RequestKind::ReadBlock, {}, block}, Feature::Iso15693ReadBlock));
}

Task<NfcResult<void>> WriteBlock(std::shared_ptr<TagLease> tag, std::uint16_t block, Bytes data) {
  if (data.empty()) co_return Failure<void>(ErrorCode::InvalidArgument, "Block data cannot be empty.");
  auto result = co_await Execute(std::move(tag), {RequestKind::WriteBlock, std::move(data), block},
                                 Feature::Iso15693WriteBlock);
  if (!result.Succeeded()) co_return NfcResult<void>::Failure(result.Error());
  co_return NfcResult<void>::Success();
}

Task<NfcResult<Tag>> Next(std::shared_ptr<ReaderSessionImpl> state) {
  return AwaitCallback<NfcResult<Tag>>([state = std::move(state)](auto complete) -> Cancel {
    if (!state || state->closed) {
      complete.Complete(state ? NfcResult<Tag>::Failure(*state->closed)
                              : Failure<Tag>(ErrorCode::SessionClosed, "The reader session closed."));
      return {};
    }
    if (const auto tag = state->tag.lock(); state->discovery || (tag && !tag->closed)) {
      complete.Complete(Failure<Tag>(ErrorCode::Busy, "Close the current tag or discovery request first."));
      return {};
    }
    auto pending = std::make_shared<Pending<Tag>>(complete);
    state->discovery = pending;
    try {
      pending->cancel = state->platform->Discover(
          [weak = state->weak_from_this(), pending](NfcResult<std::shared_ptr<PlatformTag>> result) mutable {
            if (auto session = weak.lock()) session->Accept(pending, std::move(result));
            else if (result.Succeeded()) result.Value()->Close();
          });
    } catch (...) {
      state->discovery.reset();
      complete.Fail(std::current_exception());
      return {};
    }
    return [state, pending] {
      if (state->discovery == pending) {
        state->discovery.reset();
        if (pending->cancel) std::exchange(pending->cancel, {})();
      }
    };
  });
}

Task<void> WaitReleased(std::shared_ptr<ReaderSessionImpl> state) {
  return AwaitCallback<void>([state = std::move(state)](auto complete) -> Cancel {
    if (!state || state->released) {
      complete.Complete();
      return {};
    }
    const auto observer = state->release_observers.insert(state->release_observers.end(), complete);
    return [state, observer] { if (!state->released) state->release_observers.erase(observer); };
  });
}

} // namespace
} // namespace nfc::detail

namespace huxerui::nfc {

Tag::Tag(std::shared_ptr<detail::TagLease> lease) : lease_(std::move(lease)) {}
Tag::Tag(Tag&&) noexcept = default;
Tag& Tag::operator=(Tag&& other) noexcept {
  if (this != &other) {
    Close();
    lease_ = std::move(other.lease_);
  }
  return *this;
}
Tag::~Tag() { Close(); }
void Tag::Close() noexcept {
  if (lease_) lease_->Close(detail::Error(ErrorCode::SessionClosed, "The tag lease closed."));
}
TagInfo Tag::GetInfo() const { return lease_ ? lease_->info : TagInfo{}; }
Task<NfcResult<NdefStatus>> Tag::QueryNdefStatusAsync() const { return detail::Status(lease_); }
Task<NfcResult<std::optional<NdefMessage>>> Tag::ReadNdefAsync() const { return detail::Read(lease_); }
Task<NfcResult<void>> Tag::WriteNdefAsync(NdefMessage message) const { return detail::Write(lease_, std::move(message)); }
Task<NfcResult<ApduResponse>> Tag::TransmitApduAsync(Bytes command) const { return detail::Apdu(lease_, std::move(command)); }
Task<NfcResult<Bytes>> Tag::ReadIso15693BlockAsync(std::uint16_t block) const { return detail::ReadBlock(lease_, block); }
Task<NfcResult<void>> Tag::WriteIso15693BlockAsync(std::uint16_t block, Bytes data) const {
  return detail::WriteBlock(lease_, block, std::move(data));
}

ReaderSession::ReaderSession(std::shared_ptr<detail::ReaderSessionImpl> impl) : impl_(std::move(impl)) {}
ReaderSession::ReaderSession(ReaderSession&&) noexcept = default;
ReaderSession& ReaderSession::operator=(ReaderSession&& other) noexcept {
  if (this != &other) {
    Close();
    impl_ = std::move(other.impl_);
  }
  return *this;
}
ReaderSession::~ReaderSession() { Close(); }
void ReaderSession::Close() noexcept {
  if (impl_) impl_->Close(detail::Error(ErrorCode::SessionClosed, "The reader session closed."));
}
Task<void> ReaderSession::WaitReleasedAsync() const { return detail::WaitReleased(impl_); }
Task<NfcResult<Tag>> ReaderSession::NextTagAsync() const { return detail::Next(impl_); }

void Install(ApplicationContext& context) {
  detail::InstallPlatformReader(context);
  auto service = std::make_shared<detail::InstalledReader>();
  context.OnLifecycleChanged([weak = std::weak_ptr(service)](ApplicationLifecycleState lifecycle) {
    if (lifecycle != ApplicationLifecycleState::Background) return;
    if (auto installed = weak.lock()) {
      if (auto session = installed->session.lock()) {
        session->Close(detail::Error(ErrorCode::Backgrounded, "The application left the foreground."));
      }
    }
  });
  context.Provide(std::move(service));
}

Task<NfcResult<std::vector<ReaderInfo>>> EnumerateReadersAsync() {
  try {
    (void)UseService<detail::InstalledReader>();
  } catch (const std::logic_error&) {
    co_return detail::Failure<std::vector<ReaderInfo>>(ErrorCode::NotConfigured, "Install the NFC reader service first.");
  }
  co_return co_await detail::EnumeratePlatformReaders();
}

NfcResult<ReaderSession> OpenReaderSession(ReaderOptions options) {
  using namespace detail;
  std::shared_ptr<InstalledReader> installed;
  try {
    installed = UseService<InstalledReader>();
  } catch (const std::logic_error&) {
    return Failure<ReaderSession>(ErrorCode::NotConfigured, "Install the NFC reader service first.");
  }
  try {
    auto window = UseWindow();
    if (!window.IsOpen() || window.LifecycleState() != WindowLifecycleState::Active) {
      return Failure<ReaderSession>(ErrorCode::NotForeground, "An active window is required to start NFC.");
    }
    auto reservation = ReserveReader("NFC");
    if (!reservation) return Failure<ReaderSession>(ErrorCode::Busy, "The application already reserves NFC.");
    auto opened = OpenPlatformReader(options);
    if (!opened.Succeeded()) return NfcResult<ReaderSession>::Failure(opened.Error());
    auto state = std::make_shared<ReaderSessionImpl>();
    state->platform = std::move(opened).Value();
    state->reservation = std::move(reservation);
    state->platform->OnClosed([weak = state->weak_from_this()](NfcError error) {
      if (auto session = weak.lock()) session->Close(std::move(error));
    });
    state->monitor = UseApplicationTaskScope().Launch(MonitorWindow(state, window));
    installed->session = state;
    return NfcResult<ReaderSession>::Success(ReaderSession(std::move(state)));
  } catch (const std::logic_error& error) {
    return Failure<ReaderSession>(ErrorCode::NotForeground, error.what());
  } catch (const std::exception& error) {
    return Failure<ReaderSession>(ErrorCode::IoError, error.what());
  }
}

namespace {
template<class T>
Task<NfcResult<T>> TapError() {
  co_return detail::Failure<T>(ErrorCode::NotConfigured, "Install the NFC reader service first.");
}
}

Task<NfcResult<NdefMessage>> ReadNdefOnTap() {
  try {
    (void)UseService<detail::InstalledReader>();
  } catch (const std::logic_error&) {
    return TapError<NdefMessage>();
  }
  return detail::StartPlatformTapRead();
}

Task<NfcResult<void>> WriteNdefOnTap(NdefMessage message, NdefTapWritePolicy policy) {
  try {
    (void)UseService<detail::InstalledReader>();
  } catch (const std::logic_error&) {
    return TapError<void>();
  }
  return detail::StartPlatformTapWrite(std::move(message), policy);
}

} // namespace nfc
