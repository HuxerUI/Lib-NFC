#pragma once

#include <functional>
#include <span>
#include <variant>

#include <huxerui/nfc.h>
#include <huxerui/nfc_card_emulation.h>

namespace huxerui::nfc::detail {

using Cancel = std::function<void()>;
template<class T> using Completion = std::function<void(NfcResult<T>)>;

inline NfcError Error(ErrorCode code, std::string message, bool effect_unknown = false) {
  return {code, std::move(message), effect_unknown, std::nullopt};
}

template<class T>
NfcResult<T> Failure(ErrorCode code, std::string message) {
  return NfcResult<T>::Failure(Error(code, std::move(message)));
}

enum class RequestKind { Status, ReadNdef, WriteNdef, Apdu, ReadBlock, WriteBlock };

struct Request {
  RequestKind kind;
  Bytes data;
  std::uint16_t block = 0;
};

using Response = std::variant<std::monostate, NdefStatus, Bytes>;

class PlatformTag {
public:
  virtual ~PlatformTag() = default;
  virtual TagInfo Info() const = 0;
  virtual Cancel Execute(Request request, Completion<Response> complete) = 0;
  virtual void Close() noexcept = 0;
};

class PlatformReader {
public:
  virtual ~PlatformReader() = default;
  virtual Cancel Discover(Completion<std::shared_ptr<PlatformTag>> complete) = 0;
  virtual void Close(std::function<void()> released) noexcept = 0;
  virtual void OnClosed(std::function<void(NfcError)> handler) = 0;
};

void InstallPlatformReader(ApplicationContext& context);
Task<NfcResult<std::vector<ReaderInfo>>> EnumeratePlatformReaders();
NfcResult<std::shared_ptr<PlatformReader>> OpenPlatformReader(const ReaderOptions& options);

Task<NfcResult<NdefMessage>> StartPlatformTapRead();
Task<NfcResult<void>> StartPlatformTapWrite(NdefMessage message, NdefTapWritePolicy policy);

NfcResult<Bytes> EncodeNdef(const NdefMessage& message);
NfcResult<NdefMessage> DecodeNdef(std::span<const std::byte> bytes);
bool IsCommandApdu(std::span<const std::byte> command);
bool IsExtendedApdu(std::span<const std::byte> command);
NfcResult<ApduResponse> DecodeApdu(Bytes response);

struct ReaderReservation {
  explicit ReaderReservation(std::string value) : key(std::move(value)) {}
  ~ReaderReservation();
  std::string key;
};

std::shared_ptr<ReaderReservation> ReserveReader(std::string key);
std::optional<NfcError> WindowError(const WindowHandle& window);
bool HasFeature(const std::vector<Feature>& features, Feature feature);

} // namespace nfc::detail

namespace huxerui::nfc::card_emulation::detail {

using nfc::detail::Cancel;
using nfc::detail::Completion;

class PlatformEmulation {
public:
  using Reply = std::function<void(Bytes)>;
  virtual ~PlatformEmulation() = default;
  virtual Cancel Start(Options options, std::function<void(Bytes, Reply)> command,
                       std::function<void()> link_ended, std::function<void(NfcError)> closed,
                       Completion<void> complete) = 0;
  virtual void Close(std::function<void()> released) noexcept = 0;
};

void InstallPlatformEmulation(ApplicationContext& context);
Task<NfcResult<Capabilities>> QueryPlatformEmulation();
NfcResult<std::shared_ptr<PlatformEmulation>> OpenPlatformEmulation();

} // namespace nfc::card_emulation::detail
