#pragma once

/// @file
/// @brief Foreground host card emulation using application-defined ISO 7816 APDU handlers.
///
/// Include <huxerui/nfc_card_emulation.h> and link HuxerUI::NFC, or import NFC. Register
/// card_emulation::Install in AppOptions::application_hooks and configure the host's AID routes.
/// Use the application thread to start, own, and close these sessions. See docs/design/nfc-api.md
/// for Android service declarations and iOS entitlements.

#include <functional>

#include <huxerui/nfc.h>

namespace huxerui::nfc::card_emulation {

/// @brief Host card emulation support and observed system eligibility.
struct Capabilities {
  /// Whether this platform adapter supports processing APDUs in the application.
  /// Check availability separately for missing host configuration or current eligibility.
  bool host_apdu = false;
  /// Observed eligibility. Ready means a start can be attempted. The system still decides route admission.
  Availability availability = Availability::Unavailable;
};

/// @brief A subset of the application's permitted AID routes for this session.
struct Options {
  /// Nonempty list of exact binary AIDs, each 5 to 16 bytes.
  /// Configure these AIDs in the host package. The system owns registration and route selection.
  std::vector<Bytes> aids;
};

/// @brief One command received over an active link.
struct Command {
  /// Session-local link identity, shared by commands on the same link. A new link gets a new identity.
  std::uint64_t link_id = 0;
  /// Complete command APDU bytes.
  Bytes apdu;
};

/// @brief Callbacks owned by the session and invoked on the application thread.
struct Callbacks {
  /// Required callback. Receives an owned Command and returns a Task yielding one APDU response or an NFC error.
  /// Put a protocol-level status such as 6D00 in a successful ApduResponse. Return an NFC error for a failure
  /// to produce a response. The session may cancel the Task on timeout, link loss, or closure.
  /// Keep processing short. Platform and peer deadlines can expire before the library's response deadline.
  std::function<Task<NfcResult<ApduResponse>>(Command)> on_command;
  /// Optional callback that receives the completed link ID while the session is active.
  /// Use it to release per-link state. Use Session::WaitClosedAsync() to observe session termination.
  std::function<void(std::uint64_t link_id)> on_link_ended;
};

namespace detail {
struct SessionImpl;
} // namespace detail

/// @brief Move-only owner of a foreground card emulation session.
///
/// The session owns its APDU callbacks and the platform route reservation. Closing it or destroying it
/// stops command delivery. An active reader session and card emulation use the same reservation.
class Session final {
public:
  Session(Session&& other) noexcept;
  Session& operator=(Session&& other) noexcept;
  ~Session();

  /// @brief Stops accepting commands, cancels active handlers, and requests platform route release.
  ///
  /// Use WaitClosedAsync() to wait for platform release before starting another NFC session.
  /// Repeated calls and calls on a moved-from handle have no additional effect.
  void Close() noexcept;

  /// @brief Observes session termination and platform route release.
  ///
  /// Awaiting this Task leaves an active session open. Canceling this observer affects only the wait.
  /// @return A Task yielding success after explicit closure and release, or an NFC error indicating the reason
  /// for system termination. A moved-from handle completes successfully.
  Task<NfcResult<void>> WaitClosedAsync() const;

private:
  explicit Session(std::shared_ptr<detail::SessionImpl> impl);
  std::shared_ptr<detail::SessionImpl> impl_;
  friend Task<NfcResult<Session>> StartAsync(Options options, Callbacks callbacks);
};

/// @brief Checks platform support and current eligibility without opening an emulation session.
/// @return A Task yielding Capabilities or an NFC query error. A successful snapshot may report no
/// host APDU support or a platform that currently cannot start emulation.
/// @pre Install() is registered and the Task runs on the application thread.
Task<NfcResult<Capabilities>> QueryCapabilitiesAsync();

/// @brief Prepares the application's foreground card emulation route.
///
/// The platform owns route selection. A successful start can wait for a compatible reader to select one of the
/// allowed AIDs. APDU delivery begins on the matching link. Retain the session while serving commands.
/// @param options Owned list of AIDs within the host's permitted routes.
/// @param callbacks Owned callbacks. Callbacks::on_command is required.
/// @return A Task yielding a move-only Session or an NFC error. InvalidArgument denotes missing command handling
/// or invalid AIDs. NotForeground denotes an unavailable originating window and Busy denotes a reserved adapter.
/// @pre Install() is registered. Launch the Task from the originating foreground window, outside composition.
///
/// This example accepts SELECT for a host-configured AID. Await it from the TaskScope child that owns the session.
/// Cancel that child through its TaskHandle to stop the example.
/// @code{.cpp}
/// #include <huxerui/nfc_card_emulation.h>
/// #include <utility>
///
/// using namespace huxerui;
///
/// Task<nfc::NfcResult<void>> ServeExampleAid(Bytes configured_aid) {
///   namespace emulation = nfc::card_emulation;
///   auto started = co_await emulation::StartAsync(
///       {.aids = {std::move(configured_aid)}},
///       {.on_command = [](emulation::Command command) -> Task<nfc::NfcResult<nfc::ApduResponse>> {
///          const bool select = command.apdu.size() >= 4 && command.apdu[1] == std::byte{0xA4} &&
///                              command.apdu[2] == std::byte{0x04};
///          co_return nfc::NfcResult<nfc::ApduResponse>::Success(
///              {.data = {}, .sw1 = static_cast<std::uint8_t>(select ? 0x90 : 0x6D), .sw2 = 0x00});
///        },
///        .on_link_ended = {}});
///   if (!started.Succeeded()) co_return nfc::NfcResult<void>::Failure(started.Error());
///   auto session = std::move(started).Value();
///   co_return co_await session.WaitClosedAsync();
/// }
/// @endcode
Task<NfcResult<Session>> StartAsync(Options options, Callbacks callbacks);

/// @brief Installs host card emulation independently of the NFC reader hook.
/// @param context Application context borrowed for the duration of its installation hook.
/// @pre Register once in AppOptions::application_hooks. Configure the host's service or entitlements separately.
void Install(ApplicationContext& context);

} // namespace nfc::card_emulation
