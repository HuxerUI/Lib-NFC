#import <Foundation/Foundation.h>

#include "../../../src/nfc_platform.h"

@protocol HUXNFCEmulationAdapter
+ (void)query:(void (^)(BOOL supported, NSString* status))result;
- (void)startWithReady:(void (^)(NSString* error))ready
               command:(void (^)(NSData* bytes, void (^reply)(NSData*)))command
             linkEnded:(void (^)(void))linkEnded
                closed:(void (^)(NSString* error))closed;
- (void)closeWithReleased:(void (^)(void))released;
@end

namespace huxerui::nfc::card_emulation::detail {
namespace {
using nfc::detail::Error;
using nfc::detail::Failure;

Class AdapterClass() { return NSClassFromString(@"HUXNFCEmulationBridge"); }

NSString* Hex(const Bytes& bytes) {
  auto result = [NSMutableString stringWithCapacity:bytes.size() * 2];
  for (auto byte : bytes) [result appendFormat:@"%02X", std::to_integer<unsigned>(byte)];
  return result;
}

NSArray* AllowedAids() {
  id value = [NSBundle.mainBundle objectForInfoDictionaryKey:@"HuxerUINFCHostCardAIDs"];
  return [value isKindOfClass:NSArray.class] ? value : @[];
}

NfcError EmulationError(NSString* status) {
  ErrorCode code = ErrorCode::IoError;
  if ([status isEqualToString:@"unsupported"]) code = ErrorCode::Unsupported;
  else if ([status isEqualToString:@"permission"]) code = ErrorCode::PermissionDenied;
  else if ([status isEqualToString:@"disabled"]) code = ErrorCode::Disabled;
  else if ([status isEqualToString:@"unavailable"]) code = ErrorCode::Unavailable;
  else if ([status isEqualToString:@"user-canceled"]) code = ErrorCode::UserCanceled;
  else if ([status isEqualToString:@"timeout"]) code = ErrorCode::TimedOut;
  else if ([status isEqualToString:@"closed"]) code = ErrorCode::SessionClosed;
  return Error(code, "Core NFC card emulation ended.");
}

class IosEmulation final : public PlatformEmulation {
public:
  explicit IosEmulation(id<HUXNFCEmulationAdapter> adapter) : adapter_(adapter) {}

  Cancel Start(Options options, std::function<void(Bytes, Reply)> command,
               std::function<void()> link_ended, std::function<void(NfcError)> closed,
               Completion<void> complete) override {
    NSArray* allowed = AllowedAids();
    for (const auto& aid : options.aids) {
      if (![allowed containsObject:Hex(aid)]) {
        complete(Failure<void>(ErrorCode::NotConfigured, "Declare the permitted AIDs in HuxerUINFCHostCardAIDs."));
        return {};
      }
    }
    [adapter_ startWithReady:^(NSString* error) {
      complete(error ? NfcResult<void>::Failure(EmulationError(error)) : NfcResult<void>::Success());
    } command:^(NSData* bytes, void (^reply)(NSData*)) {
      const auto* data = static_cast<const std::byte*>(bytes.bytes);
      command(bytes.length ? Bytes(data, data + bytes.length) : Bytes{}, [reply](Bytes answer) {
        reply([NSData dataWithBytes:answer.data() length:answer.size()]);
      });
    } linkEnded:^{ link_ended(); } closed:^(NSString* error) { closed(EmulationError(error)); }];
    return {};
  }

  void Close(std::function<void()> released) noexcept override {
    [adapter_ closeWithReleased:^{ released(); }];
  }

private:
  __strong id<HUXNFCEmulationAdapter> adapter_;
};

} // namespace

void InstallPlatformEmulation(ApplicationContext&) {}

Task<NfcResult<Capabilities>> QueryPlatformEmulation() {
  return AwaitCallback<NfcResult<Capabilities>>([](auto completion) -> Cancel {
    Class adapter = AdapterClass();
    if (!adapter) {
      completion.Complete(NfcResult<Capabilities>::Success({false, Availability::NotConfigured}));
      return {};
    }
    [(id<HUXNFCEmulationAdapter>)adapter query:^(BOOL supported, NSString* status) {
      Availability availability = Availability::Unavailable;
      if (supported && !AllowedAids().count) availability = Availability::NotConfigured;
      else if ([status isEqualToString:@"ready"]) availability = Availability::Ready;
      completion.Complete(NfcResult<Capabilities>::Success({static_cast<bool>(supported), availability}));
    }];
    return {};
  });
}

NfcResult<std::shared_ptr<PlatformEmulation>> OpenPlatformEmulation() {
  Class adapter = AdapterClass();
  if (!adapter) {
    return Failure<std::shared_ptr<PlatformEmulation>>(ErrorCode::NotConfigured, "Link the NFC Swift adapter.");
  }
  return NfcResult<std::shared_ptr<PlatformEmulation>>::Success(std::make_shared<IosEmulation>([adapter new]));
}

} // namespace nfc::card_emulation::detail
