#include "nfc_platform.h"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if !defined(__EMSCRIPTEN__)
namespace huxerui::nfc::detail {
Task<NfcResult<NdefMessage>> StartPlatformTapRead() {
  co_return Failure<NdefMessage>(ErrorCode::Unsupported, "Web NFC is unavailable on this platform.");
}
Task<NfcResult<void>> StartPlatformTapWrite(NdefMessage, NdefTapWritePolicy) {
  co_return Failure<void>(ErrorCode::Unsupported, "Web NFC is unavailable on this platform.");
}
} // namespace nfc::detail
#endif

#if !defined(__ANDROID__) && (!defined(__APPLE__) || !TARGET_OS_IOS)
namespace huxerui::nfc::card_emulation::detail {
void InstallPlatformEmulation(ApplicationContext&) {}
Task<NfcResult<Capabilities>> QueryPlatformEmulation() {
  co_return NfcResult<Capabilities>::Success({});
}
NfcResult<std::shared_ptr<PlatformEmulation>> OpenPlatformEmulation() {
  return nfc::detail::Failure<std::shared_ptr<PlatformEmulation>>(ErrorCode::Unsupported,
                                                                 "Host card emulation is unavailable.");
}
} // namespace nfc::card_emulation::detail
#endif
