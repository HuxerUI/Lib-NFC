#import <CoreNFC/CoreNFC.h>
#import <UIKit/UIKit.h>

#include <huxerui/ios/platform_registry.h>

#include "../../../src/nfc_platform.h"

namespace huxerui::nfc::detail {
class IosReader;
}

@interface HUXNFCTagDelegate : NSObject <NFCNDEFReaderSessionDelegate, NFCTagReaderSessionDelegate> {
@public
  std::weak_ptr<huxerui::nfc::detail::IosReader> reader;
}
@end

namespace huxerui::nfc::detail {
namespace {

constexpr char module_name[] = "nfc/ios-reader";

NSData* Data(std::span<const std::byte> bytes) {
  return [NSData dataWithBytes:bytes.data() length:bytes.size()];
}

Bytes Copy(NSData* data) {
  if (!data.length) return {};
  const auto* bytes = static_cast<const std::byte*>(data.bytes);
  return Bytes(bytes, bytes + data.length);
}

NfcError AppleError(NSError* error, bool sent = false) {
  ErrorCode code = ErrorCode::IoError;
  switch (error.code) {
    case NFCReaderErrorUnsupportedFeature: code = ErrorCode::Unsupported; break;
    case NFCReaderErrorSecurityViolation: code = ErrorCode::NotConfigured; break;
    case NFCReaderErrorRadioDisabled: code = ErrorCode::Disabled; break;
    case NFCReaderErrorInvalidParameter:
    case NFCReaderErrorInvalidParameterLength:
    case NFCReaderErrorParameterOutOfBound: code = ErrorCode::InvalidArgument; break;
    case NFCReaderTransceiveErrorTagConnectionLost:
    case NFCReaderTransceiveErrorTagNotConnected: code = ErrorCode::TagLost; break;
    case NFCReaderTransceiveErrorSessionInvalidated:
    case NFCReaderSessionInvalidationErrorSessionTerminatedUnexpectedly: code = ErrorCode::SessionClosed; break;
    case NFCReaderSessionInvalidationErrorUserCanceled: code = ErrorCode::UserCanceled; break;
    case NFCReaderSessionInvalidationErrorSessionTimeout: code = ErrorCode::TimedOut; break;
    case NFCReaderSessionInvalidationErrorSystemIsBusy: code = ErrorCode::Busy; break;
    case NFCNdefReaderSessionErrorTagNotWritable: code = ErrorCode::ReadOnly; break;
    case NFCNdefReaderSessionErrorTagSizeTooSmall: code = ErrorCode::CapacityExceeded; break;
    default: break;
  }
  NfcError result = Error(code, error.localizedDescription.UTF8String ?: "Core NFC reported an error.", sent);
  if (NSNumber* tag_error = error.userInfo[NFCISO15693TagResponseErrorKey]) {
    result.code = ErrorCode::TagRejected;
    result.iso15693_error = tag_error.unsignedCharValue;
  }
  if (result.code == ErrorCode::ReadOnly || result.code == ErrorCode::CapacityExceeded ||
      result.code == ErrorCode::InvalidArgument) result.effect_unknown = false;
  return result;
}

class IosTag final : public PlatformTag {
public:
  IosTag(id tag, ReaderMode mode, Cancel release, Cancel interrupt)
      : tag_(tag), mode_(mode), release_(std::move(release)), interrupt_(std::move(interrupt)) {}
  ~IosTag() override { Close(); }

  TagInfo Info() const override {
    if (mode_ == ReaderMode::Ndef) return {{Feature::NdefStatus, Feature::NdefRead, Feature::NdefWrite}, {}, {}, {}};
    if (mode_ == ReaderMode::Iso7816) {
      id<NFCISO7816Tag> tag = tag_;
      return {{Feature::Iso7816}, Copy(tag.identifier), {}, {}};
    }
    id<NFCISO15693Tag> tag = tag_;
    return {{Feature::Iso15693ReadBlock, Feature::Iso15693WriteBlock}, Copy(tag.identifier), {}, {}};
  }

  Cancel Execute(Request request, Completion<Response> complete) override {
    auto live = std::make_shared<bool>(true);
    const auto finish = ^(Response response, NSError* error, bool sent) {
      dispatch_async(dispatch_get_main_queue(), ^{
        if (!*live) return;
        complete(error ? NfcResult<Response>::Failure(AppleError(error, sent))
                       : NfcResult<Response>::Success(std::move(response)));
      });
    };
    switch (request.kind) {
      case RequestKind::Status: {
        [(id<NFCNDEFTag>)tag_ queryNDEFStatusWithCompletionHandler:^(NFCNDEFStatus status, NSUInteger capacity, NSError* error) {
          finish(status == NFCNDEFStatusNotSupported ? NdefStatus{} : NdefStatus{
                     NdefFormat::Formatted, status == NFCNDEFStatusReadWrite, capacity}, error, false);
        }];
        break;
      }
      case RequestKind::ReadNdef: {
        [(id<NFCNDEFTag>)tag_ readNDEFWithCompletionHandler:^(NFCNDEFMessage* message, NSError* error) {
          if (error.code == NFCNdefReaderSessionErrorZeroLengthMessage) error = nil;
          NdefMessage records;
          for (NFCNDEFPayload* record in message.records) {
            records.push_back({static_cast<NdefTnf>(record.typeNameFormat), Copy(record.type),
                               Copy(record.identifier), Copy(record.payload)});
          }
          if (records.empty() || error) {
            finish(Bytes{}, error, false);
          } else {
            auto encoded = EncodeNdef(records);
            if (encoded.Succeeded()) finish(std::move(encoded).Value(), nil, false);
            else dispatch_async(dispatch_get_main_queue(), ^{
              if (*live) complete(NfcResult<Response>::Failure(encoded.Error()));
            });
          }
        }];
        break;
      }
      case RequestKind::WriteNdef: {
        id<NFCNDEFTag> tag = tag_;
        NFCNDEFMessage* message = [NFCNDEFMessage ndefMessageWithData:Data(request.data)];
        if (!message) {
          complete(Failure<Response>(ErrorCode::InvalidNdef, "Core NFC could not construct the NDEF message."));
          break;
        }
        const auto size = request.data.size();
        [tag queryNDEFStatusWithCompletionHandler:^(NFCNDEFStatus status, NSUInteger capacity, NSError* error) {
          dispatch_async(dispatch_get_main_queue(), ^{
            if (!*live) return;
            if (error) complete(NfcResult<Response>::Failure(AppleError(error)));
            else if (status == NFCNDEFStatusNotSupported) {
              complete(Failure<Response>(ErrorCode::NotNdefFormatted, "The tag has no recognized NDEF mapping."));
            } else if (status != NFCNDEFStatusReadWrite) {
              complete(Failure<Response>(ErrorCode::ReadOnly, "The NDEF tag is read-only."));
            } else if (size > capacity) {
              complete(Failure<Response>(ErrorCode::CapacityExceeded, "The NDEF message is too large."));
            } else {
              [tag writeNDEF:message completionHandler:^(NSError* failure) {
                finish(std::monostate{}, failure, true);
              }];
            }
          });
        }];
        break;
      }
      case RequestKind::Apdu: {
        NFCISO7816APDU* apdu = [[NFCISO7816APDU alloc] initWithData:Data(request.data)];
        if (!apdu) {
          complete(Failure<Response>(ErrorCode::InvalidArgument, "Core NFC could not construct the APDU."));
          break;
        }
        [(id<NFCISO7816Tag>)tag_ sendCommandAPDU:apdu completionHandler:^(NSData* data, uint8_t sw1, uint8_t sw2, NSError* error) {
          auto answer = Copy(data);
          answer.push_back(std::byte(sw1));
          answer.push_back(std::byte(sw2));
          finish(std::move(answer), error, true);
        }];
        break;
      }
      case RequestKind::ReadBlock:
      case RequestKind::WriteBlock: {
        const auto block = request.block;
        id<NFCISO15693Tag> tag = tag_;
        if (request.kind == RequestKind::ReadBlock) {
          void (^read)(NSData*, NSError*) = ^(NSData* bytes, NSError* error) {
            finish(Copy(bytes), error, false);
          };
          if (block <= 255) [tag readSingleBlockWithRequestFlags:NFCISO15693RequestFlagHighDataRate blockNumber:block completionHandler:read];
          else [tag extendedReadSingleBlockWithRequestFlags:NFCISO15693RequestFlagHighDataRate blockNumber:block completionHandler:read];
        } else {
          NSData* data = Data(request.data);
          void (^read)(NSData*, NSError*) = ^(NSData* current, NSError* error) {
            dispatch_async(dispatch_get_main_queue(), ^{
              if (!*live) return;
              if (error) {
                complete(NfcResult<Response>::Failure(AppleError(error)));
                return;
              }
              if (current.length != data.length) {
                complete(Failure<Response>(ErrorCode::InvalidArgument, "Supply one full ISO 15693 block."));
                return;
              }
              void (^written)(NSError*) = ^(NSError* failure) { finish(std::monostate{}, failure, true); };
              if (block <= 255) [tag writeSingleBlockWithRequestFlags:NFCISO15693RequestFlagHighDataRate blockNumber:block dataBlock:data completionHandler:written];
              else [tag extendedWriteSingleBlockWithRequestFlags:NFCISO15693RequestFlagHighDataRate blockNumber:block dataBlock:data completionHandler:written];
            });
          };
          if (block <= 255) [tag readSingleBlockWithRequestFlags:NFCISO15693RequestFlagHighDataRate blockNumber:block completionHandler:read];
          else [tag extendedReadSingleBlockWithRequestFlags:NFCISO15693RequestFlagHighDataRate blockNumber:block completionHandler:read];
        }
        break;
      }
    }
    return [live, interrupt = interrupt_] {
      *live = false;
      interrupt();
    };
  }

  void Close() noexcept override {
    if (auto release = std::exchange(release_, {})) release();
    tag_ = nil;
  }

private:
  __strong id tag_;
  ReaderMode mode_;
  Cancel release_;
  Cancel interrupt_;
};

} // namespace

class IosReader final : public PlatformReader, public std::enable_shared_from_this<IosReader> {
public:
  IosReader(UIViewController* owner, ReaderMode mode) : owner_(owner), mode_(mode) {}

  Cancel Discover(Completion<std::shared_ptr<PlatformTag>> complete) override {
    if (invalid_) {
      complete(Failure<std::shared_ptr<PlatformTag>>(ErrorCode::SessionClosed, "The iOS NFC session closed."));
      return {};
    }
    if (!owner_ || !owner_.viewIfLoaded.window) {
      complete(Failure<std::shared_ptr<PlatformTag>>(ErrorCode::NotForeground, "The original iOS window is unavailable."));
      return {};
    }
    auto generation = ++generation_;
    discovery_ = std::move(complete);
    if (!session_) {
      delegate_ = [HUXNFCTagDelegate new];
      delegate_->reader = weak_from_this();
      if (mode_ == ReaderMode::Ndef) {
        session_ = [[NFCNDEFReaderSession alloc] initWithDelegate:delegate_ queue:dispatch_get_main_queue()
                                       invalidateAfterFirstRead:NO];
      } else {
        auto polling = mode_ == ReaderMode::Iso15693 ? NFCPollingISO15693 : NFCPollingISO14443;
        session_ = [[NFCTagReaderSession alloc] initWithPollingOption:polling delegate:delegate_
                                                               queue:dispatch_get_main_queue()];
      }
      session_.alertMessage = @"Hold the device near an NFC tag.";
      [session_ beginSession];
    } else if (!connecting_) {
      Restart();
    }
    return [weak = weak_from_this(), generation] {
      if (auto self = weak.lock(); self && self->generation_ == generation) {
        ++self->generation_;
        self->discovery_ = {};
      }
    };
  }

  void Close(std::function<void()> released) noexcept override {
    discovery_ = {};
    ++generation_;
    if (invalid_ || !session_) {
      invalid_ = true;
      released();
      return;
    }
    releasing_ = std::move(released);
    [session_ invalidateSession];
  }

  void OnClosed(std::function<void(NfcError)> handler) override { closed_ = std::move(handler); }

  void Invalidated(NSError* error) {
    invalid_ = true;
    session_ = nil;
    if (releasing_) std::exchange(releasing_, {})();
    else if (closed_) closed_(AppleError(error));
  }

  void Detected(NSArray* tags) {
    if (!discovery_ || invalid_ || releasing_ || connecting_) return;
    if (tags.count != 1) {
      session_.alertMessage = @"Present one NFC tag.";
      Restart();
      return;
    }
    id tag = tags.firstObject;
    if ((mode_ == ReaderMode::Iso7816 && ![tag conformsToProtocol:@protocol(NFCISO7816Tag)]) ||
        (mode_ == ReaderMode::Iso15693 && ![tag conformsToProtocol:@protocol(NFCISO15693Tag)])) {
      session_.alertMessage = @"Present a compatible NFC tag.";
      Restart();
      return;
    }
    const auto generation = generation_;
    connecting_ = true;
    auto retained = shared_from_this();
    void (^connected)(NSError*) = ^(NSError* error) {
      dispatch_async(dispatch_get_main_queue(), ^{
        (void)retained;
        connecting_ = false;
        if (!discovery_ || invalid_ || releasing_) return;
        if (generation != generation_) {
          Restart();
          return;
        }
        auto complete = std::exchange(discovery_, {});
        if (error) complete(NfcResult<std::shared_ptr<PlatformTag>>::Failure(AppleError(error)));
        else {
          complete(NfcResult<std::shared_ptr<PlatformTag>>::Success(std::make_shared<IosTag>(tag, mode_,
              [weak = weak_from_this(), generation] {
                if (auto self = weak.lock(); self && self->generation_ == generation) ++self->generation_;
              }, [weak = weak_from_this()] {
                if (auto self = weak.lock(); self && !self->invalid_ && !self->releasing_ && self->closed_) {
                  self->closed_(Error(ErrorCode::SessionClosed, "Core NFC closed to interrupt a pending tag request."));
                }
              })));
        }
      });
    };
    if (mode_ == ReaderMode::Ndef) [(NFCNDEFReaderSession*)session_ connectToTag:tag completionHandler:connected];
    else [(NFCTagReaderSession*)session_ connectToTag:tag completionHandler:connected];
  }

private:
  void Restart() {
    if (mode_ == ReaderMode::Ndef) [(NFCNDEFReaderSession*)session_ restartPolling];
    else [(NFCTagReaderSession*)session_ restartPolling];
  }
  __weak UIViewController* owner_;
  __strong NFCReaderSession* session_ = nil;
  __strong HUXNFCTagDelegate* delegate_ = nil;
  ReaderMode mode_;
  Completion<std::shared_ptr<PlatformTag>> discovery_;
  std::function<void(NfcError)> closed_;
  std::function<void()> releasing_;
  std::uint64_t generation_ = 0;
  bool invalid_ = false;
  bool connecting_ = false;
};

void InstallPlatformReader(ApplicationContext& context) {
  context.RegisterPlatformModule<std::shared_ptr<PlatformReader>, ReaderMode>(
      module_name, ios::WindowPlatformModuleFactory<std::shared_ptr<PlatformReader>, ReaderMode>{
        .create = [](UiWindow&, UIViewController* owner, const ReaderMode& mode) -> std::shared_ptr<PlatformReader> {
          return std::make_shared<IosReader>(owner, mode);
        },
      });
}

bool HasUsageDescription() {
  id description = [NSBundle.mainBundle objectForInfoDictionaryKey:@"NFCReaderUsageDescription"];
  return [description isKindOfClass:NSString.class] && [(NSString*)description length] > 0;
}

bool HasAidList() {
  id aids = [NSBundle.mainBundle objectForInfoDictionaryKey:@"com.apple.developer.nfc.readersession.iso7816.select-identifiers"];
  return [aids isKindOfClass:NSArray.class] && [(NSArray*)aids count] > 0;
}

Task<NfcResult<std::vector<ReaderInfo>>> EnumeratePlatformReaders() {
  if (!NFCReaderSession.readingAvailable) co_return NfcResult<std::vector<ReaderInfo>>::Success({});
  std::vector features{Feature::TagDiscovery, Feature::NdefRead, Feature::NdefWrite, Feature::NdefStatus,
                       Feature::Iso15693ReadBlock, Feature::Iso15693WriteBlock};
  if (HasAidList()) features.push_back(Feature::Iso7816);
  co_return NfcResult<std::vector<ReaderInfo>>::Success({
      {{"built-in"}, "Core NFC", ReaderKind::BuiltIn,
       HasUsageDescription() ? Availability::Ready : Availability::NotConfigured, std::move(features)}});
}

NfcResult<std::shared_ptr<PlatformReader>> OpenPlatformReader(const ReaderOptions& options) {
  if (options.reader && options.reader->value != "built-in") {
    return Failure<std::shared_ptr<PlatformReader>>(ErrorCode::ReaderDisconnected, "Unknown Core NFC reader.");
  }
  if (!NFCReaderSession.readingAvailable) {
    return Failure<std::shared_ptr<PlatformReader>>(ErrorCode::Unavailable, "Core NFC is unavailable.");
  }
  if (!HasUsageDescription() || (options.mode == ReaderMode::Iso7816 && !HasAidList())) {
    return Failure<std::shared_ptr<PlatformReader>>(ErrorCode::NotConfigured, "Configure Core NFC usage and reader AIDs.");
  }
  return NfcResult<std::shared_ptr<PlatformReader>>::Success(
      OpenPlatformModule<std::shared_ptr<PlatformReader>>(module_name, options.mode));
}

} // namespace nfc::detail

@implementation HUXNFCTagDelegate
- (void)readerSession:(NFCNDEFReaderSession*)session didDetectNDEFs:(NSArray<NFCNDEFMessage*>*)messages {
  (void)session;
  (void)messages;
}
- (void)readerSession:(NFCNDEFReaderSession*)session didDetectTags:(NSArray<id<NFCNDEFTag>>*)tags {
  if (auto owner = reader.lock()) owner->Detected(tags);
}
- (void)readerSession:(NFCNDEFReaderSession*)session didInvalidateWithError:(NSError*)error {
  if (auto owner = reader.lock()) owner->Invalidated(error);
}
- (void)tagReaderSession:(NFCTagReaderSession*)session didDetectTags:(NSArray<__kindof id<NFCTag>>*)tags {
  if (auto owner = reader.lock()) owner->Detected(tags);
}
- (void)tagReaderSession:(NFCTagReaderSession*)session didInvalidateWithError:(NSError*)error {
  if (auto owner = reader.lock()) owner->Invalidated(error);
}
@end
