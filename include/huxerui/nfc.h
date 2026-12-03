#pragma once

/// @file
/// @brief Foreground NFC reader sessions, NDEF messages, and tag protocol I/O.
///
/// Include <huxerui/nfc.h> and link HuxerUI::NFC, or import NFC. Register Install in
/// AppOptions::application_hooks. Reader sessions and tag handles belong to the
/// application thread. Run their Tasks on that thread through a HuxerUI TaskScope.
///
/// Functions named Async return lazy Tasks. OpenReaderSession() reserves a reader immediately,
/// and the Web tap functions submit their requests during the current user action.
/// NDEF value helpers are synchronous and do not require an application or reader.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <huxerui/app.h>
#include <huxerui/data.h>
#include <huxerui/task.h>

namespace huxerui::nfc {

/// @brief Portable failure categories for the NFC service, reader, or tag.
enum class ErrorCode {
  Unsupported,            ///< The selected platform, reader, or tag lacks the requested operation.
  NotConfigured,          ///< The application is missing a required declaration or entitlement.
  Unavailable,            ///< The reader or its platform service is currently unavailable.
  Disabled,               ///< NFC is disabled in system settings.
  PermissionDenied,       ///< The system or user denied access.
  NotForeground,          ///< The original application window cannot start the operation.
  UserActivationRequired, ///< The browser requires a trusted user action.
  Busy,                   ///< The reader or tag already has incompatible work in progress.
  InvalidArgument,        ///< The caller supplied an invalid option, address, or command.
  InvalidNdef,            ///< The supplied or received NDEF data is invalid.
  NotNdefFormatted,       ///< The platform could not establish a formatted NDEF mapping on the tag.
  ReadOnly,               ///< The tag or its NDEF mapping is read-only.
  CapacityExceeded,       ///< The encoded NDEF message exceeds the known capacity.
  TagRejected,            ///< The tag returned a protocol error.
  UserCanceled,           ///< The user dismissed a system NFC session or prompt.
  TimedOut,               ///< The system, reader, or protocol timed out.
  Backgrounded,           ///< The original application window or browser page left the foreground.
  SessionClosed,          ///< The session or tag lease has ended.
  TagLost,                ///< The tag left the reader's field.
  TagReset,               ///< The connection lost its protocol state and requires a new tag lease.
  ReaderDisconnected,     ///< The selected reader disconnected.
  IoError,                ///< The operation failed without a more specific portable cause.
};

/// @brief Failure information produced by an NFC operation.
struct NfcError {
  /// Stable category for application recovery.
  ErrorCode code;
  /// Diagnostic text. Use code for program decisions.
  std::string message;
  /// A submitted operation may have changed the tag before this failure was reported.
  /// Reacquire and inspect the tag before retrying an operation with an unknown effect.
  bool effect_unknown = false;
  /// ISO 15693 tag error byte, when supplied by the platform.
  std::optional<std::uint8_t> iso15693_error;
};

/// @brief Owns a successful value or an NFC error.
///
/// Check Succeeded() before accessing Value() or Error(). Accessing the other branch throws
/// std::logic_error. Accessors borrow the stored value. Use std::move(result).Value() to transfer
/// a move-only value such as a Tag or ReaderSession. A canceled Task delivers no result.
/// @tparam T Owned success type, or void when success carries no value.
template <class T> using NfcResult = Result<T, NfcError>;

/// @brief Current availability as far as the platform can determine without opening a session.
enum class Availability {
  Ready,            ///< The endpoint can be attempted.
  Unknown,          ///< Readiness can only be established by starting an operation.
  Disabled,         ///< The system reports that NFC is disabled.
  NotConfigured,    ///< A required application declaration is missing.
  PermissionDenied, ///< Access is denied.
  Unavailable,      ///< An endpoint or service exists but cannot be used currently.
};

/// @brief Kind of endpoint as reported by its platform adapter.
enum class ReaderKind {
  BuiltIn,  ///< An integrated reader exposed by the operating system.
  External, ///< An attached reader.
  Browser,  ///< Web NFC, which selects the reader and tag.
  Unknown,  ///< The platform does not identify how the reader is attached.
};

/// @brief Operations a reader or an acquired tag can attempt.
enum class Feature {
  TagDiscovery,       ///< Discovery yielding an individually acquired tag.
  NdefRead,           ///< Reading the acquired tag's NDEF message.
  NdefWrite,          ///< Replacing a message on an already formatted tag.
  NdefStatus,         ///< Querying NDEF format, capacity, and access where available.
  Iso7816,            ///< Exchanging ISO 7816 command and response APDUs.
  Iso15693ReadBlock,   ///< Reading one ISO 15693 block.
  Iso15693WriteBlock,  ///< Writing one ISO 15693 block.
  NdefReadOnTap,      ///< Reading a browser-selected tag on contact.
  NdefWriteOnTap,     ///< Writing a browser-selected tag on contact.
};

/// @brief Opaque reader identity within the current application run.
struct ReaderId {
  /// Opaque platform value. Pass an ID from EnumerateReadersAsync() unchanged.
  /// Refresh the list when devices change. Browser endpoints are represented for capability display.
  std::string value;

  bool operator==(const ReaderId&) const = default;
};

/// @brief Snapshot of one endpoint and the features its adapter can attempt.
struct ReaderInfo {
  /// Discovery identity. Re-enumerate after device changes.
  ReaderId id;
  /// Human-readable name.
  std::string display_name;
  /// How the endpoint is exposed to the application.
  ReaderKind kind;
  /// Last observed availability.
  Availability availability;
  /// Operations the endpoint can attempt with a compatible tag.
  std::vector<Feature> features;
};

/// @brief Selects the discovery and I/O path used by a reader session.
enum class ReaderMode {
  Ndef,     ///< Discover a tag for NDEF operations.
  Iso7816,  ///< Discover a target for ISO 7816 command APDUs.
  Iso15693, ///< Discover a target for addressed ISO 15693 block operations.
};

/// @brief Options captured when starting a reader session.
struct ReaderOptions {
  /// Reader to reserve. Use an ID from EnumerateReadersAsync() with the requested feature.
  /// When absent, use the platform's default reader for the selected mode.
  std::optional<ReaderId> reader;
  /// Mode for this session.
  ReaderMode mode = ReaderMode::Ndef;
};

/// @brief Type Name Format of a logical NDEF record.
enum class NdefTnf : std::uint8_t {
  Empty = 0,       ///< An empty record.
  WellKnown = 1,   ///< An NFC Forum well-known type.
  Media = 2,       ///< A media type.
  AbsoluteUri = 3, ///< An absolute URI type.
  External = 4,    ///< An NFC Forum external type.
  Unknown = 5,     ///< An opaque payload with no type name.
};

/// @brief One logical NDEF record after any on-tag chunks have been reassembled.
struct NdefRecord {
  /// Interpretation of type and payload.
  NdefTnf tnf = NdefTnf::Empty;
  /// Record type bytes.
  Bytes type;
  /// Record identifier bytes, when present.
  Bytes id;
  /// Type-specific payload bytes.
  Bytes payload;
};

/// Ordered NDEF records. Encoders require at least one record.
/// Tag::ReadNdefAsync() represents a formatted tag with no message as std::nullopt.
/// A message containing an Empty record is a present message.
using NdefMessage = std::vector<NdefRecord>;

/// @brief Decoded NFC Forum Text record.
struct NdefText {
  /// UTF-8 text.
  std::string text;
  /// Language code carried by the record.
  std::string language;
};

/// @brief Creates a well-known NDEF Text record with UTF-8 encoding.
/// @param utf8 Valid UTF-8 text. The text may be empty.
/// @param language Language code of 1 to 63 ASCII letters, digits, or hyphens, such as "en" or "zh-CN".
/// @return An owned record on success, or InvalidArgument if either input is invalid.
NfcResult<NdefRecord> MakeTextRecord(std::string_view utf8, std::string_view language);

/// @brief Creates a well-known NDEF URI record with NFC Forum prefix compression.
/// @param uri Absolute URI in UTF-8, with a scheme and without ASCII spaces or control characters.
/// @return An owned record on success, or InvalidArgument if the input is invalid.
NfcResult<NdefRecord> MakeUriRecord(std::string_view uri);

/// @brief Decodes a well-known NDEF Text record.
/// @param record Record to inspect. The decoded value owns its text and language code.
/// @return UTF-8 text and its language code on success. InvalidNdef indicates a different record type,
/// malformed text or language data, or an invalid encoding.
NfcResult<NdefText> DecodeTextRecord(const NdefRecord& record);

/// @brief Decodes a well-known NDEF URI record and expands its prefix.
/// @param record Record to inspect.
/// @return An owned absolute URI on success, or InvalidNdef for a different record type or invalid URI data.
NfcResult<std::string> DecodeUriRecord(const NdefRecord& record);

/// @brief Calculates the size of the library's NDEF encoder output.
/// @param message Nonempty collection of logical records.
/// @return The encoded size in bytes, including record headers and IDs. Tag mapping overhead, such as a Type 4
/// length field, is excluded. Returns InvalidNdef for invalid records or CapacityExceeded if the size overflows.
NfcResult<std::size_t> EncodedNdefSize(const NdefMessage& message);

/// @brief Whether the adapter recognizes a formatted NDEF mapping.
enum class NdefFormat {
  Formatted,    ///< An initialized NDEF mapping is known.
  NotFormatted, ///< The tag is known to lack an initialized NDEF mapping.
  Unknown,      ///< The adapter cannot establish the format.
};

/// @brief NDEF mapping properties observed during discovery or a status request.
struct NdefStatus {
  /// Whether the selected tag has an initialized NDEF mapping.
  NdefFormat format = NdefFormat::Unknown;
  /// True for writable, false for read-only, or std::nullopt if write access could not be determined.
  std::optional<bool> writable;
  /// Maximum encoded NDEF message bytes, excluding mapping overhead, if known.
  std::optional<std::size_t> capacity_bytes;
};

/// @brief Capabilities for the duration of one tag lease.
struct TagInfo {
  /// Operations exposed for this tag in the selected mode.
  std::vector<Feature> features;
  /// Platform-provided identifier for display or diagnostics. It may be absent or randomized.
  std::optional<Bytes> identifier;
  /// Maximum encoded command APDU bytes, if known.
  std::optional<std::size_t> max_apdu_command_bytes;
  /// True if extended-length APDUs are supported, false if restricted to short APDUs,
  /// or std::nullopt if the platform did not report its extended-length support.
  std::optional<bool> extended_apdu;
};

/// @brief A complete ISO 7816 response, including its two status bytes.
struct ApduResponse {
  /// Bytes preceding SW1 and SW2.
  Bytes data;
  /// First status byte.
  std::uint8_t sw1 = 0;
  /// Second status byte.
  std::uint8_t sw2 = 0;
};

namespace detail {
struct ReaderSessionImpl;
struct TagLease;
} // namespace detail

/// @brief Move-only lease on a tag acquired by a ReaderSession.
///
/// A lease does not keep the reader session alive. Close the lease, or destroy it, before asking the
/// session for another tag. Only one request may be pending on the tag. If the tag moves away,
/// the connection resets, or a pending tag request is canceled, acquire a new lease before further I/O.
/// TaskHandle::Cancel() suppresses delivery to the canceled Task. A write already sent to the tag
/// may complete after cancellation. Read the tag again before retrying a write whose result is unknown.
///
/// Tag operations report Unsupported when the acquired tag does not expose the requested feature,
/// and Busy if another request is in flight. An operation on a retired lease returns its recorded
/// terminal error when available.
class Tag final {
public:
  Tag(Tag&& other) noexcept;
  Tag& operator=(Tag&& other) noexcept;
  ~Tag();

  /// @brief Obtains the discovery snapshot without contacting the tag.
  /// @return An owned snapshot, available after lease closure. A moved-from handle yields an empty snapshot.
  TagInfo GetInfo() const;

  /// @brief Queries the tag's NDEF mapping, write access, and capacity.
  /// @return A Task yielding NdefStatus or an NFC error. The result can include unknown properties.
  /// Some platforms return information captured during discovery.
  Task<NfcResult<NdefStatus>> QueryNdefStatusAsync() const;

  /// @brief Reads and decodes the tag's NDEF message.
  /// @return A Task yielding an owned message, successful std::nullopt for a formatted tag with no message,
  /// or an NFC error. Malformed message data returns InvalidNdef.
  Task<NfcResult<std::optional<NdefMessage>>> ReadNdefAsync() const;

  /// @brief Replaces the entire message on an already formatted tag.
  ///
  /// The platform checks the NDEF mapping, write access, and known capacity before writing.
  /// @param message Owned, nonempty message containing ordered logical records.
  /// @return A Task yielding success after platform acknowledgement or an NFC error such as ReadOnly,
  /// CapacityExceeded, or NotNdefFormatted. Call ReadNdefAsync() to verify a successful write.
  Task<NfcResult<void>> WriteNdefAsync(NdefMessage message) const;

  /// @brief Exchanges one ISO 7816 command and response APDU.
  ///
  /// Handle follow-up commands such as GET RESPONSE or a retry with the corrected Le in the caller.
  /// @param command Owned, complete command APDU, including the header and applicable Lc, data, and Le fields.
  /// @return A Task yielding ApduResponse when the tag supplies a complete response, including a non-success status,
  /// or an NFC error. InvalidArgument indicates invalid APDU encoding and Unsupported can indicate a connection limit.
  ///
  /// Open the reader with ReaderMode::Iso7816. This example selects the NFC Forum Type 4 NDEF application.
  /// The result's value indicates whether the tag accepted SELECT. A transport failure returns an NFC error.
  /// @code{.cpp}
  /// #include <huxerui/nfc.h>
  /// #include <span>
  /// #include <utility>
  ///
  /// using namespace huxerui;
  ///
  /// Task<nfc::NfcResult<bool>> SelectNdefApplication(nfc::ReaderSession session) {
  ///   auto found = co_await session.NextTagAsync();
  ///   if (!found.Succeeded()) co_return nfc::NfcResult<bool>::Failure(found.Error());
  ///   auto tag = std::move(found).Value();
  ///   constexpr unsigned char select[] = {
  ///       0x00, 0xA4, 0x04, 0x00, 0x07, 0xD2, 0x76, 0x00, 0x00, 0x85, 0x01, 0x01, 0x00,
  ///   };
  ///   const auto bytes = std::as_bytes(std::span(select));
  ///   auto response = co_await tag.TransmitApduAsync(Bytes(bytes.begin(), bytes.end()));
  ///   if (!response.Succeeded()) co_return nfc::NfcResult<bool>::Failure(response.Error());
  ///   const auto& apdu = response.Value();
  ///   co_return nfc::NfcResult<bool>::Success(apdu.sw1 == 0x90 && apdu.sw2 == 0x00);
  /// }
  /// @endcode
  Task<NfcResult<ApduResponse>> TransmitApduAsync(Bytes command) const;

  /// @brief Reads one block from the ISO 15693 tag held by this lease.
  /// @param block Zero-based block address. Addresses above 255 use the extended block commands.
  /// @return A Task yielding the owned block data or an NFC error. If the tag reports a protocol error,
  /// NfcError::iso15693_error may contain the error byte.
  Task<NfcResult<Bytes>> ReadIso15693BlockAsync(std::uint16_t block) const;

  /// @brief Writes one complete block to the ISO 15693 tag held by this lease.
  /// @param block Zero-based address. Addresses above 255 use the extended block commands.
  /// @param data Owned contents of exactly one block. The configured adapters first read the block to check its size.
  /// @return A Task yielding success after platform acknowledgement or an NFC error. An empty buffer or a buffer
  /// with the wrong block size returns InvalidArgument.
  Task<NfcResult<void>> WriteIso15693BlockAsync(std::uint16_t block, Bytes data) const;

  /// @brief Ends the lease and requests platform cleanup.
  ///
  /// A still-awaited I/O request completes with a closure error. To acquire another tag, use
  /// ReaderSession::NextTagAsync(). The platform may report Busy while cleaning up the previous lease.
  /// Repeated calls and calls on a moved-from handle have no additional effect.
  void Close() noexcept;

private:
  explicit Tag(std::shared_ptr<detail::TagLease> lease);
  std::shared_ptr<detail::TagLease> lease_;
  friend struct detail::ReaderSessionImpl;
};

/// @brief Move-only owner of a reader session bound to its originating foreground window.
/// An application can reserve one reader or card emulation session at a time.
class ReaderSession final {
public:
  ReaderSession(ReaderSession&& other) noexcept;
  ReaderSession& operator=(ReaderSession&& other) noexcept;
  ~ReaderSession();

  /// @brief Starts or resumes discovery and acquires one tag in the selected mode.
  ///
  /// The caller must keep this session alive while waiting for and using the tag. After a lease ends,
  /// a later call can acquire the same physical tag as a new lease.
  /// @return A Task yielding an owning Tag lease or an NFC error. A pending discovery, active lease or unreleased
  /// platform connection can return Busy. A closed session returns its recorded terminal error.
  Task<NfcResult<Tag>> NextTagAsync() const;

  /// @brief Ends discovery and invalidates the tag lease immediately.
  ///
  /// Close() requests platform release and returns without waiting for it. Explicit closure reports SessionClosed
  /// to still-awaited operations. Use WaitReleasedAsync() before reserving the reader again. Repeated calls and calls
  /// on a moved-from handle have no additional effect.
  void Close() noexcept;

  /// @brief Observes platform release after Close() or a terminal platform event.
  ///
  /// Awaiting this Task leaves an active session open. Canceling the observer leaves ongoing cleanup active.
  /// @return A Task that completes once the reservation is released. A moved-from handle completes immediately.
  /// Discovery and tag operations deliver errors from a terminal platform event separately.
  Task<void> WaitReleasedAsync() const;

private:
  explicit ReaderSession(std::shared_ptr<detail::ReaderSessionImpl> impl);
  std::shared_ptr<detail::ReaderSessionImpl> impl_;
  friend NfcResult<ReaderSession> OpenReaderSession(ReaderOptions options);
};

/// @brief Enumerates recognized NFC endpoints without requesting authorization.
/// @return A Task yielding an owned reader snapshot. An empty successful snapshot means no endpoint was recognized.
/// A detected endpoint may have limited features or report unclear readiness. A platform discovery failure returns an error.
/// @pre Install() is registered and the Task runs on the application thread.
Task<NfcResult<std::vector<ReaderInfo>>> EnumerateReadersAsync();

/// @brief Reserves a reader session for the current foreground application window.
/// @param options Reader identity and discovery mode. Omit the identity to use the platform default.
/// @return A move-only session on success, or an immediate error such as NotForeground or Busy. Platform startup and
/// discovery outcomes are delivered through ReaderSession::NextTagAsync().
/// @pre Install() is registered. Call on the application thread from the originating window's event or Task,
/// outside composition. Web NFC uses ReadNdefOnTap() and WriteNdefOnTap().
///
/// With the reader hook installed, call this helper from a button's click callback. Keep the returned
/// TaskHandle to implement a cancel button. The Task owns the reader session until completion or cancellation.
/// @code{.cpp}
/// #include <huxerui/huxerui.h>
/// #include <huxerui/nfc.h>
/// #include <utility>
///
/// using namespace huxerui;
///
/// TaskHandle WriteUriAndReadBack(TaskScope tasks, State<std::string> status) {
///   auto record = nfc::MakeUriRecord("https://example.com/setup");
///   if (!record.Succeeded()) {
///     status = record.Error().message;
///     return {};
///   }
///   auto opened = nfc::OpenReaderSession();
///   if (!opened.Succeeded()) {
///     status = opened.Error().message;
///     return {};
///   }
///   return tasks.Launch([session = std::move(opened).Value(), message = nfc::NdefMessage{std::move(record).Value()},
///                        status]() mutable -> Task<void> {
///     auto found = co_await session.NextTagAsync();
///     if (!found.Succeeded()) {
///       status = found.Error().message;
///       co_return;
///     }
///     auto tag = std::move(found).Value();
///     auto written = co_await tag.WriteNdefAsync(std::move(message));
///     if (!written.Succeeded()) {
///       status = written.Error().effect_unknown ? "Write result unknown. Read the tag before retrying."
///                                               : written.Error().message;
///       co_return;
///     }
///     auto read = co_await tag.ReadNdefAsync();
///     if (!read.Succeeded()) {
///       status = "Write completed. Readback failed. " + read.Error().message;
///     } else if (read.Value()) {
///       auto uri = nfc::DecodeUriRecord(read.Value()->front());
///       status = uri.Succeeded() ? uri.Value() : uri.Error().message;
///     } else {
///       status = std::string("Write completed. The tag returned no NDEF message.");
///     }
///   });
/// }
/// @endcode
NfcResult<ReaderSession> OpenReaderSession(ReaderOptions options = {});

/// @brief Opts into the browser's write behavior, including formatting a compatible blank tag.
enum class NdefTapWritePolicy {
  FillOrFormat,      ///< Preserve existing NDEF records. A compatible blank tag may be formatted.
  OverwriteOrFormat, ///< Allow replacement of existing NDEF records and formatting of a compatible blank tag.
};

/// @brief Starts a one-shot browser NFC read during the current user action.
///
/// Call directly from a click or other trusted browser event, then move the returned Task into a TaskScope factory.
/// Destroying the Task before it starts or canceling it aborts a pending scan.
/// @return A Task yielding the first NDEF message read by the browser or an NFC error. The result has no tag lease.
/// @pre Install() is registered. Use a visible, secure top-level page with Web NFC support.
/// @code{.cpp}
/// #include <huxerui/huxerui.h>
/// #include <huxerui/nfc.h>
/// #include <utility>
///
/// using namespace huxerui;
///
/// View WebNdefExample() {
///   auto tasks = UseTaskScope();
///   auto status = UseState(std::string("Ready to scan"));
///   return Column{
///       Text(static_cast<std::string>(status)),
///       Button("Read tag").OnClick([tasks, status] {
///         auto read = nfc::ReadNdefOnTap();
///         (void)tasks.Launch([read = std::move(read), status]() mutable -> Task<void> {
///           const auto result = co_await std::move(read);
///           status = result.Succeeded() ? std::to_string(result.Value().size()) + " NDEF record(s)"
///                                       : result.Error().message;
///         });
///       }),
///   };
/// }
///
/// const Application application{WebNdefExample, {.application_hooks = {nfc::Install}}};
/// @endcode
Task<NfcResult<NdefMessage>> ReadNdefOnTap();

/// @brief Starts a one-shot browser NFC write during the current user action.
///
/// The browser selects the tag presented while the request is armed. Its record representation can differ from the
/// original NDEF encoding. Call directly from the event and await the returned Task as for ReadNdefOnTap().
/// Destroying an unconsumed Task aborts a pending request. A write already sent to a tag may still take effect.
/// @param message Owned, nonempty NDEF message expressible through the browser's record types.
/// @param policy Explicitly allows formatting and controls replacement of existing NDEF records.
/// @return A Task yielding success after browser acknowledgement or an NFC error. Browser errors sometimes leave
/// the reason for a rejected write ambiguous.
/// @pre Install() is registered. Use a visible, secure top-level page with Web NFC support.
Task<NfcResult<void>> WriteNdefOnTap(NdefMessage message, NdefTapWritePolicy policy);

/// @brief Installs reader discovery, tag I/O, and Web NFC support for one application.
/// @param context Application context borrowed for the duration of its installation hook.
/// @pre Register once in AppOptions::application_hooks. Supply the required platform permissions in the host package.
void Install(ApplicationContext& context);

} // namespace nfc
