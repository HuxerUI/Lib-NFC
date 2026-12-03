#include "nfc_platform.h"

#include <algorithm>
#include <chrono>
#include <list>

namespace huxerui::nfc::card_emulation::detail {
namespace {
using namespace std::chrono_literals;
using nfc::detail::Error;
using nfc::detail::Failure;

struct InstalledEmulation {
  std::weak_ptr<SessionImpl> session;
};
}

struct SessionImpl : std::enable_shared_from_this<SessionImpl> {
  std::shared_ptr<PlatformEmulation> platform;
  std::shared_ptr<nfc::detail::ReaderReservation> reservation;
  Callbacks callbacks;
  TaskScope tasks;
  TaskHandle monitor;
  TaskHandle command_task;
  TaskHandle deadline;
  std::list<CallbackCompletion<NfcResult<void>>> observers;
  std::optional<CallbackCompletion<NfcResult<void>>> starting;
  std::optional<NfcError> error;
  std::vector<Bytes> aids;
  std::uint64_t link = 0;
  std::uint64_t generation = 0;
  bool active_link = false;
  bool pending = false;
  bool closed = false;
  bool released = false;

  void Close(std::optional<NfcError> reason = {}) noexcept {
    if (closed) return;
    closed = true;
    error = std::move(reason);
    monitor.Cancel();
    command_task.Cancel();
    deadline.Cancel();
    if (auto waiting = std::exchange(starting, {})) {
      waiting->Complete(NfcResult<void>::Failure(error.value_or(Error(ErrorCode::SessionClosed, "Emulation closed."))));
    }
    auto keepalive = platform;
    platform->Close([weak = weak_from_this(), platform = std::move(keepalive),
                     reservation = std::move(reservation)]() mutable {
      reservation.reset();
      if (auto state = weak.lock()) {
        state->released = true;
        for (auto& observer : std::exchange(state->observers, {})) {
          observer.Complete(state->error ? NfcResult<void>::Failure(*state->error) : NfcResult<void>::Success());
        }
      }
      platform.reset();
    });
  }

  ~SessionImpl() { Close(); }

  void EndLink() {
    if (closed || !active_link) return;
    active_link = false;
    pending = false;
    command_task.Cancel();
    deadline.Cancel();
    if (callbacks.on_link_ended) {
      try {
        callbacks.on_link_ended(link);
      } catch (...) {
        Close(Error(ErrorCode::IoError, "The link-ended handler failed."));
      }
    }
  }

  static Task<void> Handle(std::weak_ptr<SessionImpl> weak, std::uint64_t generation, Command command,
                           PlatformEmulation::Reply reply);
  static Task<void> Expire(std::weak_ptr<SessionImpl> weak, std::uint64_t generation, PlatformEmulation::Reply reply);

  void Receive(Bytes bytes, PlatformEmulation::Reply reply) {
    if (closed) return;
    if (!nfc::detail::IsCommandApdu(bytes)) {
      reply({std::byte{0x67}, std::byte{0x00}});
      return;
    }
    if (!active_link || (bytes[1] == std::byte{0xA4} && bytes[2] == std::byte{0x04})) {
      if (bytes.size() < 5 || bytes[1] != std::byte{0xA4} || bytes[2] != std::byte{0x04}) {
        reply({std::byte{0x69}, std::byte{0x85}});
        return;
      }
      const auto offset = nfc::detail::IsExtendedApdu(bytes) && bytes.size() >= 7 ? 7u : 5u;
      const auto length = offset == 7 ? (std::to_integer<std::size_t>(bytes[5]) << 8) |
                                           std::to_integer<std::size_t>(bytes[6])
                                      : std::to_integer<std::size_t>(bytes[4]);
      if (length > bytes.size() - offset || !std::ranges::any_of(aids, [&](const Bytes& aid) {
            return std::ranges::equal(aid, std::span(bytes).subspan(offset, length));
          })) {
        EndLink();
        reply({std::byte{0x6A}, std::byte{0x82}});
        return;
      }
      if (!active_link) {
        active_link = true;
        ++link;
      }
    }
    if (pending) {
      reply({std::byte{0x69}, std::byte{0x85}});
      return;
    }
    pending = true;
    const auto id = ++generation;
    command_task = tasks.Launch(Handle(weak_from_this(), id, {link, std::move(bytes)}, reply));
    deadline = tasks.Launch(Expire(weak_from_this(), id, std::move(reply)));
  }
};

Task<void> SessionImpl::Handle(std::weak_ptr<SessionImpl> weak, std::uint64_t generation, Command command,
                                PlatformEmulation::Reply reply) {
  auto state = weak.lock();
  if (!state || state->closed || !state->pending || generation != state->generation) co_return;
  Bytes response{std::byte{0x6F}, std::byte{0x00}};
  try {
    auto on_command = state->callbacks.on_command;
    state.reset();
    auto result = co_await on_command(std::move(command));
    if (result.Succeeded()) {
      auto value = std::move(result).Value();
      response = std::move(value.data);
      response.push_back(std::byte(value.sw1));
      response.push_back(std::byte(value.sw2));
    }
  } catch (...) {
  }
  state = weak.lock();
  if (!state || state->closed || !state->pending || generation != state->generation) co_return;
  state->pending = false;
  state->deadline.Cancel();
  reply(std::move(response));
}

Task<void> SessionImpl::Expire(std::weak_ptr<SessionImpl> weak, std::uint64_t generation,
                                PlatformEmulation::Reply reply) {
  co_await Delay(750ms);
  auto state = weak.lock();
  if (!state || state->closed || !state->pending || generation != state->generation) co_return;
  state->pending = false;
  state->command_task.Cancel();
  reply({std::byte{0x64}, std::byte{0x00}});
}

namespace {

Task<void> Monitor(std::weak_ptr<SessionImpl> weak, WindowHandle window) {
  for (;;) {
    auto state = weak.lock();
    if (!state || state->closed) co_return;
    if (auto error = nfc::detail::WindowError(window)) {
      state->Close(std::move(error));
      co_return;
    }
    state.reset();
    co_await Delay(100ms);
  }
}

Task<NfcResult<void>> Begin(std::shared_ptr<SessionImpl> state, Options options) {
  return AwaitCallback<NfcResult<void>>([state = std::move(state), options = std::move(options)](auto complete) mutable {
    state->starting = complete;
    auto weak = state->weak_from_this();
    auto cancel = state->platform->Start(std::move(options),
        [weak](Bytes bytes, PlatformEmulation::Reply reply) {
          if (auto locked = weak.lock()) locked->Receive(std::move(bytes), std::move(reply));
        },
        [weak] { if (auto locked = weak.lock()) locked->EndLink(); },
        [weak](NfcError error) { if (auto locked = weak.lock()) locked->Close(std::move(error)); },
        [weak](NfcResult<void> result) {
          if (auto locked = weak.lock()) {
            if (auto starting = std::exchange(locked->starting, {})) starting->Complete(std::move(result));
          }
        });
    return [state, cancel = std::move(cancel)] {
      if (cancel) cancel();
      state->Close();
    };
  });
}

Task<NfcResult<void>> Wait(std::shared_ptr<SessionImpl> state) {
  return AwaitCallback<NfcResult<void>>([state = std::move(state)](auto complete) -> Cancel {
    if (!state || state->released) {
      complete.Complete(state && state->error ? NfcResult<void>::Failure(*state->error) : NfcResult<void>::Success());
      return {};
    }
    const auto observer = state->observers.insert(state->observers.end(), complete);
    return [state, observer] { if (!state->released) state->observers.erase(observer); };
  });
}
} // namespace
} // namespace nfc::card_emulation::detail

namespace huxerui::nfc::card_emulation {

Session::Session(std::shared_ptr<detail::SessionImpl> impl) : impl_(std::move(impl)) {}
Session::Session(Session&&) noexcept = default;
Session& Session::operator=(Session&& other) noexcept {
  if (this != &other) {
    Close();
    impl_ = std::move(other.impl_);
  }
  return *this;
}
Session::~Session() { Close(); }
void Session::Close() noexcept { if (impl_) impl_->Close(); }
Task<NfcResult<void>> Session::WaitClosedAsync() const { return detail::Wait(impl_); }

void Install(ApplicationContext& context) {
  detail::InstallPlatformEmulation(context);
  auto service = std::make_shared<detail::InstalledEmulation>();
  context.OnLifecycleChanged([weak = std::weak_ptr(service)](ApplicationLifecycleState lifecycle) {
    if (lifecycle != ApplicationLifecycleState::Background) return;
    if (auto installed = weak.lock()) {
      if (auto session = installed->session.lock()) {
        session->Close(nfc::detail::Error(ErrorCode::Backgrounded, "The application left the foreground."));
      }
    }
  });
  context.Provide(std::move(service));
}

Task<NfcResult<Capabilities>> QueryCapabilitiesAsync() {
  try {
    (void)UseService<detail::InstalledEmulation>();
  } catch (const std::logic_error&) {
    co_return nfc::detail::Failure<Capabilities>(ErrorCode::NotConfigured, "Install card emulation first.");
  }
  co_return co_await detail::QueryPlatformEmulation();
}

Task<NfcResult<Session>> StartAsync(Options options, Callbacks callbacks) {
  using nfc::detail::Failure;
  if (!callbacks.on_command || options.aids.empty() || std::ranges::any_of(options.aids, [](const Bytes& aid) {
        return aid.size() < 5 || aid.size() > 16;
      })) {
    co_return Failure<Session>(ErrorCode::InvalidArgument, "Supply an APDU handler and valid 5 to 16 byte AIDs.");
  }
  std::shared_ptr<detail::InstalledEmulation> installed;
  try {
    installed = UseService<detail::InstalledEmulation>();
  } catch (const std::logic_error&) {
    co_return Failure<Session>(ErrorCode::NotConfigured, "Install card emulation first.");
  }
  try {
    auto window = UseWindow();
    if (!window.IsOpen() || window.LifecycleState() != WindowLifecycleState::Active) {
      co_return Failure<Session>(ErrorCode::NotForeground, "An active window is required to start card emulation.");
    }
    auto reservation = nfc::detail::ReserveReader("NFC");
    if (!reservation) co_return Failure<Session>(ErrorCode::Busy, "The application already reserves NFC.");
    auto opened = detail::OpenPlatformEmulation();
    if (!opened.Succeeded()) co_return NfcResult<Session>::Failure(opened.Error());
    auto state = std::make_shared<detail::SessionImpl>();
    state->platform = std::move(opened).Value();
    state->reservation = std::move(reservation);
    state->callbacks = std::move(callbacks);
    state->aids = options.aids;
    state->tasks = UseApplicationTaskScope();
    state->monitor = state->tasks.Launch(detail::Monitor(state, window));
    installed->session = state;
    auto started = co_await detail::Begin(state, std::move(options));
    if (state->closed && state->error) co_return NfcResult<Session>::Failure(*state->error);
    if (!started.Succeeded()) co_return NfcResult<Session>::Failure(started.Error());
    co_return NfcResult<Session>::Success(Session(std::move(state)));
  } catch (const std::logic_error& error) {
    co_return Failure<Session>(ErrorCode::NotForeground, error.what());
  } catch (const std::exception& error) {
    co_return Failure<Session>(ErrorCode::IoError, error.what());
  }
}
} // namespace nfc::card_emulation
