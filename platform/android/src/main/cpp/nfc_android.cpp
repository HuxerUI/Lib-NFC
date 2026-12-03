#include <huxerui/android/platform_registry.h>

#include "../../../../../src/nfc_platform.h"

#include <chrono>

namespace huxerui::nfc::detail {
namespace {

constexpr char reader_app[] = "nfc/reader-info";
constexpr char reader_window[] = "nfc/reader";
constexpr char emulation_app[] = "nfc/emulation-info";
constexpr char emulation_window[] = "nfc/emulation";

ErrorCode Code(std::string_view code) {
  if (code.starts_with("nfc/")) code.remove_prefix(4);
  if (code == "unsupported") return ErrorCode::Unsupported;
  if (code == "not-configured") return ErrorCode::NotConfigured;
  if (code == "disabled") return ErrorCode::Disabled;
  if (code == "permission") return ErrorCode::PermissionDenied;
  if (code == "foreground") return ErrorCode::NotForeground;
  if (code == "busy") return ErrorCode::Busy;
  if (code == "argument") return ErrorCode::InvalidArgument;
  if (code == "ndef") return ErrorCode::InvalidNdef;
  if (code == "not-formatted") return ErrorCode::NotNdefFormatted;
  if (code == "read-only") return ErrorCode::ReadOnly;
  if (code == "capacity") return ErrorCode::CapacityExceeded;
  if (code == "background") return ErrorCode::Backgrounded;
  if (code == "closed") return ErrorCode::SessionClosed;
  if (code == "lost") return ErrorCode::TagLost;
  if (code == "rejected") return ErrorCode::TagRejected;
  return ErrorCode::IoError;
}

Availability Available(std::string_view status) {
  if (status == "ready") return Availability::Ready;
  if (status == "disabled") return Availability::Disabled;
  if (status == "not-configured") return Availability::NotConfigured;
  return Availability::Unavailable;
}

NfcError ChannelError(const PlatformError& error) {
  auto result = Error(Code(error.code), error.message);
  if (error.details.Kind() == PlatformPayloadKind::Object) {
    const auto& fields = error.details.AsObject();
    if (auto sent = fields.find("sent"); sent != fields.end()) result.effect_unknown = sent->second.AsBoolean();
    if (auto status = fields.find("status"); status != fields.end()) {
      result.iso15693_error = static_cast<std::uint8_t>(status->second.AsInteger());
    }
  }
  return result;
}

Cancel Invoke(PlatformChannel channel, std::string method, PlatformPayload payload, Completion<PlatformPayload> done) {
  if (!channel.IsOpen()) {
    done(Failure<PlatformPayload>(ErrorCode::SessionClosed, "The platform NFC attachment closed."));
    return {};
  }
  auto id = channel.Invoke(std::move(method), std::move(payload),
      [done = std::move(done)](PlatformResult<PlatformPayload> result) mutable {
        if (auto failure = std::get_if<PlatformError>(&result)) {
          done(NfcResult<PlatformPayload>::Failure(ChannelError(*failure)));
        } else {
          done(NfcResult<PlatformPayload>::Success(std::get<PlatformPayload>(std::move(result))));
        }
      });
  return [channel, id] { channel.Cancel(id); };
}

Task<NfcResult<std::string>> Status(PlatformChannel channel) {
  return AwaitCallback<NfcResult<std::string>>([channel = std::move(channel)](auto completion) {
    return Invoke(channel, "info", {}, [channel, completion](NfcResult<PlatformPayload> result) {
      channel.Close();
      completion.Complete(result.Succeeded()
          ? NfcResult<std::string>::Success(std::string(result.Value().AsString()))
          : NfcResult<std::string>::Failure(result.Error()));
    });
  });
}

struct ChannelClose {
  std::function<void()> released;
  void Finish() {
    if (auto done = std::exchange(released, {})) done();
  }
};

Task<void> ObserveChannelClose(PlatformChannel channel, std::shared_ptr<ChannelClose> close) {
  while (close->released && channel.IsOpen()) co_await Delay(std::chrono::milliseconds{50});
  close->Finish();
}

void CloseChannel(PlatformChannel channel, std::function<void()> released) noexcept {
  auto close = std::make_shared<ChannelClose>(ChannelClose{std::move(released)});
  try {
    if (!channel.IsOpen()) {
      close->Finish();
      return;
    }
    (void)Invoke(channel, "close", {}, [channel, close](NfcResult<PlatformPayload>) {
      channel.Close();
      close->Finish();
    });
    (void)UseApplicationTaskScope().Launch(ObserveChannelClose(channel, close));
  } catch (...) {
    channel.Close();
    close->Finish();
  }
}

void RegisterApp(ApplicationContext& context, const char* name, const char* class_name) {
  android::JavaPlatformModuleFactory<PlatformChannel> factory;
  factory.class_name = class_name;
  factory.create = [](PlatformChannel channel) { return channel; };
  context.RegisterPlatformModule<PlatformChannel>(name, std::move(factory));
}

void RegisterWindow(ApplicationContext& context, const char* name, const char* class_name) {
  context.RegisterPlatformModule<PlatformChannel>(name,
      android::JavaWindowPlatformModuleFactory<PlatformChannel>{
          .class_name = class_name, .create = [](PlatformChannel channel) { return channel; }});
}

Bytes CopyBytes(const PlatformPayload& payload) {
  const auto bytes = payload.AsBytes();
  return Bytes(bytes.begin(), bytes.end());
}

class AndroidTag final : public PlatformTag {
public:
  AndroidTag(PlatformChannel channel, ReaderMode mode, const PlatformPayload& payload) : channel_(std::move(channel)) {
    const auto& fields = payload.AsObject();
    lease_ = fields.at("lease").AsInteger();
    if (const auto& identifier = fields.at("identifier"); !identifier.IsNull()) {
      auto bytes = CopyBytes(identifier);
      if (!bytes.empty()) info_.identifier = std::move(bytes);
    }
    if (mode == ReaderMode::Ndef) {
      info_.features = {Feature::NdefStatus};
      if (fields.at("ndef").AsBoolean()) {
        info_.features.insert(info_.features.end(), {Feature::NdefRead, Feature::NdefWrite});
      }
    } else if (mode == ReaderMode::Iso7816) {
      info_.features = {Feature::Iso7816};
      info_.max_apdu_command_bytes = static_cast<std::size_t>(fields.at("apduSize").AsInteger());
      info_.extended_apdu = fields.at("extended").AsBoolean();
    } else {
      info_.features = {Feature::Iso15693ReadBlock, Feature::Iso15693WriteBlock};
    }
  }

  TagInfo Info() const override { return info_; }

  Cancel Execute(Request request, Completion<Response> complete) override {
    PlatformPayload::Object args{{"lease", lease_}, {"kind", static_cast<int>(request.kind)},
                                 {"block", request.block}, {"data", std::move(request.data)}};
    return Invoke(channel_, "execute", PlatformPayload(std::move(args)),
        [kind = request.kind, complete = std::move(complete)](NfcResult<PlatformPayload> result) {
          if (!result.Succeeded()) return complete(NfcResult<Response>::Failure(result.Error()));
          try {
            if (kind == RequestKind::Status) {
              const auto& fields = result.Value().AsObject();
              NdefStatus status;
              status.format = static_cast<NdefFormat>(fields.at("format").AsInteger());
              if (auto writable = fields.find("writable"); writable != fields.end()) status.writable = writable->second.AsBoolean();
              if (auto capacity = fields.find("capacity"); capacity != fields.end()) {
                status.capacity_bytes = static_cast<std::size_t>(capacity->second.AsInteger());
              }
              complete(NfcResult<Response>::Success(status));
            } else if (result.Value().IsNull()) {
              complete(NfcResult<Response>::Success(std::monostate{}));
            } else {
              complete(NfcResult<Response>::Success(CopyBytes(result.Value())));
            }
          } catch (const std::exception& error) {
            complete(Failure<Response>(ErrorCode::IoError, error.what()));
          }
        });
  }

  void Close() noexcept override {
    if (!channel_.IsOpen()) return;
    try {
      (void)Invoke(channel_, "release", std::exchange(lease_, 0), [](NfcResult<PlatformPayload>) {});
    } catch (...) {
    }
  }
private:
  PlatformChannel channel_;
  TagInfo info_;
  std::int64_t lease_ = 0;
};

class AndroidReader final : public PlatformReader {
public:
  AndroidReader(PlatformChannel channel, ReaderMode mode) : channel_(std::move(channel)), mode_(mode) {}

  Cancel Discover(Completion<std::shared_ptr<PlatformTag>> complete) override {
    return Invoke(channel_, "discover", static_cast<int>(mode_),
        [channel = channel_, mode = mode_, complete = std::move(complete)](NfcResult<PlatformPayload> result) {
          if (!result.Succeeded()) return complete(NfcResult<std::shared_ptr<PlatformTag>>::Failure(result.Error()));
          try {
            complete(NfcResult<std::shared_ptr<PlatformTag>>::Success(
                std::make_shared<AndroidTag>(channel, mode, result.Value())));
          } catch (const std::exception& error) {
            complete(Failure<std::shared_ptr<PlatformTag>>(ErrorCode::IoError, error.what()));
          }
        });
  }

  void Close(std::function<void()> released) noexcept override { CloseChannel(channel_, std::move(released)); }

  void OnClosed(std::function<void(NfcError)> handler) override {
    channel_.On("closed", [handler = std::move(handler)](const PlatformPayload& payload) {
      handler(Error(Code(payload.AsString()), "The Android NFC session ended."));
    });
  }

private:
  PlatformChannel channel_;
  ReaderMode mode_;
};

class AndroidEmulation final : public card_emulation::detail::PlatformEmulation {
public:
  explicit AndroidEmulation(PlatformChannel channel) : channel_(std::move(channel)) {}

  Cancel Start(card_emulation::Options options, std::function<void(Bytes, Reply)> command,
               std::function<void()> link_ended, std::function<void(NfcError)> closed,
               Completion<void> complete) override {
    channel_.On("apdu", [channel = channel_, command = std::move(command)](const PlatformPayload& payload) {
      const auto& fields = payload.AsObject();
      const auto id = fields.at("id").AsInteger();
      command(CopyBytes(fields.at("data")), [channel, id](Bytes answer) {
        (void)Invoke(channel, "respond", PlatformPayload::Object{{"id", id}, {"data", std::move(answer)}},
                     [](NfcResult<PlatformPayload>) {});
      });
    });
    channel_.On("link-ended", [link_ended = std::move(link_ended)](const PlatformPayload&) { link_ended(); });
    channel_.On("closed", [closed = std::move(closed)](const PlatformPayload& payload) {
      closed(Error(Code(payload.AsString()), "The Android card emulation session ended."));
    });
    PlatformPayload::List aids;
    for (auto& aid : options.aids) aids.emplace_back(std::move(aid));
    return Invoke(channel_, "start", std::move(aids), [complete = std::move(complete)](NfcResult<PlatformPayload> result) {
      complete(result.Succeeded() ? NfcResult<void>::Success() : NfcResult<void>::Failure(result.Error()));
    });
  }

  void Close(std::function<void()> released) noexcept override { CloseChannel(channel_, std::move(released)); }

private:
  PlatformChannel channel_;
};

} // namespace

void InstallPlatformReader(ApplicationContext& context) {
  RegisterApp(context, reader_app, "org.huxerui.lib.nfc.NfcModule$AppFactory");
  RegisterWindow(context, reader_window, "org.huxerui.lib.nfc.NfcModule$WindowFactory");
}

Task<NfcResult<std::vector<ReaderInfo>>> EnumeratePlatformReaders() {
  try {
    auto result = co_await Status(OpenPlatformModule<PlatformChannel>(reader_app));
    if (!result.Succeeded()) co_return NfcResult<std::vector<ReaderInfo>>::Failure(result.Error());
    if (result.Value() == "absent") co_return NfcResult<std::vector<ReaderInfo>>::Success({});
    co_return NfcResult<std::vector<ReaderInfo>>::Success({
        {{"built-in"}, "Android NFC", ReaderKind::BuiltIn, Available(result.Value()),
          {Feature::TagDiscovery, Feature::NdefRead, Feature::NdefWrite, Feature::NdefStatus, Feature::Iso7816,
           Feature::Iso15693ReadBlock, Feature::Iso15693WriteBlock}}});
  } catch (const std::exception& error) {
    co_return Failure<std::vector<ReaderInfo>>(ErrorCode::NotConfigured, error.what());
  }
}

NfcResult<std::shared_ptr<PlatformReader>> OpenPlatformReader(const ReaderOptions& options) {
  if (options.reader && options.reader->value != "built-in") {
    return Failure<std::shared_ptr<PlatformReader>>(ErrorCode::ReaderDisconnected, "Unknown Android NFC reader.");
  }
  return NfcResult<std::shared_ptr<PlatformReader>>::Success(
      std::make_shared<AndroidReader>(OpenPlatformModule<PlatformChannel>(reader_window), options.mode));
}

} // namespace nfc::detail

namespace huxerui::nfc::card_emulation::detail {
using namespace nfc::detail;

void InstallPlatformEmulation(ApplicationContext& context) {
  RegisterApp(context, emulation_app, "org.huxerui.lib.nfc.EmulationModule$AppFactory");
  RegisterWindow(context, emulation_window, "org.huxerui.lib.nfc.EmulationModule$WindowFactory");
}

Task<NfcResult<Capabilities>> QueryPlatformEmulation() {
  try {
    auto status = co_await Status(OpenPlatformModule<PlatformChannel>(emulation_app));
    if (!status.Succeeded()) co_return NfcResult<Capabilities>::Failure(status.Error());
    co_return NfcResult<Capabilities>::Success({status.Value() != "absent", Available(status.Value())});
  } catch (const std::exception& error) {
    co_return Failure<Capabilities>(ErrorCode::NotConfigured, error.what());
  }
}

NfcResult<std::shared_ptr<PlatformEmulation>> OpenPlatformEmulation() {
  return NfcResult<std::shared_ptr<PlatformEmulation>>::Success(
      std::make_shared<AndroidEmulation>(OpenPlatformModule<PlatformChannel>(emulation_window)));
}
} // namespace nfc::card_emulation::detail
