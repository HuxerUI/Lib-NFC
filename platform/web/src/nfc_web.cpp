#include "../../../src/nfc_platform.h"

#include <emscripten/emscripten.h>
#include <emscripten/val.h>

#include <algorithm>

using emscripten::val;
using emscripten::EM_VAL;

EM_JS(int, HuxerUINfcWebAvailable, (), {
  return typeof NDEFReader === "function" && globalThis.isSecureContext && window.top === window;
});

EM_JS(void, HuxerUINfcWebAbort, (int id), {
  const request = Module.huxeruiNfcTap;
  if (request && request.id === id) request.abort();
});

EM_JS(void, HuxerUINfcWebStart, (int id, int writing, int overwrite, EM_VAL args), {
  const controller = new AbortController();
  let reader;
  let stopped = false;
  const dispose = () => {
    if (stopped) return false;
    stopped = true;
    if (Module.huxeruiNfcTap && Module.huxeruiNfcTap.id === id) Module.huxeruiNfcTap = null;
    document.removeEventListener("visibilitychange", onVisibility);
    if (reader) {
      reader.onreading = null;
      reader.onreadingerror = null;
    }
    controller.abort();
    return true;
  };
  const finish = (code, data) => {
    if (dispose()) _huxerui_nfc_web_complete(id, code, Emval.toHandle(data));
  };
  const onVisibility = () => {
    if (document.hidden) finish(6, "The page left the foreground.");
  };
  const failure = (error) => {
    const message = error && error.message ? error.message : "Web NFC failed.";
    switch (error && error.name) {
      case "NotAllowedError": finish(writing && !overwrite ? 8 : 2, message); break;
      case "NotSupportedError": finish(3, message); break;
      case "AbortError": finish(4, message); break;
      case "SyntaxError":
      case "TypeError": finish(5, message); break;
      default: finish(7, message); break;
    }
  };
  Module.huxeruiNfcTap = {id, abort: dispose};
  if (document.hidden) {
    onVisibility();
    return;
  }
  if (navigator.userActivation && !navigator.userActivation.isActive) {
    finish(1, "Start Web NFC from a trusted user action.");
    return;
  }
  document.addEventListener("visibilitychange", onVisibility);
  try {
    reader = new NDEFReader();
    if (writing) {
      reader.write(Emval.toValue(args), {overwrite: !!overwrite, signal: controller.signal})
          .then(() => finish(0, null), failure);
    } else {
      reader.onreading = event => finish(0, event.message.records);
      reader.onreadingerror = () => {};
      reader.scan({signal: controller.signal}).catch(failure);
    }
  } catch (error) {
    failure(error);
  }
});

namespace huxerui::nfc::detail {
namespace {

bool Present(const val& value) { return !value.isNull() && !value.isUndefined(); }

std::string Text(const val& value) { return Present(value) ? value.as<std::string>() : ""; }

std::string Text(std::span<const std::byte> bytes) {
  return bytes.empty() ? std::string{} : std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

Bytes AsBytes(std::string_view text) {
  const auto bytes = std::as_bytes(std::span(text));
  return Bytes(bytes.begin(), bytes.end());
}

Bytes Copy(const val& view) {
  if (!Present(view)) return {};
  auto input = val::global("Uint8Array").new_(view["buffer"], view["byteOffset"], view["byteLength"]);
  Bytes data(input["byteLength"].as<std::size_t>());
  if (!data.empty()) {
    val output = val(emscripten::typed_memory_view(data.size(), reinterpret_cast<unsigned char*>(data.data())));
    output.call<void>("set", input);
  }
  return data;
}

val Buffer(std::span<const std::byte> data) {
  auto result = val::global("Uint8Array").new_(data.size());
  if (!data.empty()) {
    result.call<void>("set", val(emscripten::typed_memory_view(
        data.size(), reinterpret_cast<const unsigned char*>(data.data()))));
  }
  return result;
}

NfcResult<NdefMessage> ConvertRead(const val& records) {
  NdefMessage message;
  const auto size = records["length"].as<unsigned>();
  message.reserve(size);
  for (unsigned i = 0; i < size; ++i) {
    auto platform = records[i];
    const auto kind = Text(platform["recordType"]);
    NdefRecord record;
    auto data = Copy(platform["data"]);
    if (kind == "empty") {
      record.tnf = NdefTnf::Empty;
    } else if (kind == "text") {
      auto language = Text(platform["lang"]);
      const auto encoding = Text(platform["encoding"]);
      const bool utf16 = encoding == "utf-16" || encoding == "utf-16le" || encoding == "utf-16be";
      if (language.empty() || language.size() > 63) {
        return Failure<NdefMessage>(ErrorCode::InvalidNdef, "Invalid Web NFC text language.");
      }
      record.tnf = NdefTnf::WellKnown;
      record.type = AsBytes("T");
      record.payload.push_back(std::byte(language.size() | (utf16 ? 0x80 : 0)));
      auto lang_bytes = AsBytes(language);
      record.payload.insert(record.payload.end(), lang_bytes.begin(), lang_bytes.end());
      if (encoding == "utf-16le" && (data.size() < 2 || data[0] != std::byte{0xFF} || data[1] != std::byte{0xFE})) {
        record.payload.insert(record.payload.end(), {std::byte{0xFF}, std::byte{0xFE}});
      }
      record.payload.insert(record.payload.end(), data.begin(), data.end());
      auto decoded = DecodeTextRecord(record);
      if (!decoded.Succeeded()) return NfcResult<NdefMessage>::Failure(decoded.Error());
    } else if (kind == "url") {
      auto uri = MakeUriRecord(Text(data));
      if (!uri.Succeeded()) return Failure<NdefMessage>(ErrorCode::InvalidNdef, "Invalid Web NFC URI.");
      record = std::move(uri).Value();
    } else if (kind == "mime") {
      record = {NdefTnf::Media, AsBytes(Text(platform["mediaType"])), {}, std::move(data)};
    } else if (kind == "unknown") {
      record = {NdefTnf::Unknown, {}, {}, std::move(data)};
    } else if (kind == "absolute-url") {
      record = {NdefTnf::AbsoluteUri, std::move(data), {}, {}};
    } else if (kind == "smart-poster" || kind.starts_with(':')) {
      record = {NdefTnf::WellKnown, AsBytes(kind == "smart-poster" ? "Sp" : kind.substr(1)), {}, std::move(data)};
    } else if (kind.find(':') != std::string::npos) {
      record = {NdefTnf::External, AsBytes(kind), {}, std::move(data)};
    } else {
      return Failure<NdefMessage>(ErrorCode::Unsupported, "The browser returned an unsupported NDEF record.");
    }
    record.id = AsBytes(Text(platform["id"]));
    message.push_back(std::move(record));
  }
  auto valid = EncodedNdefSize(message);
  if (!valid.Succeeded()) return NfcResult<NdefMessage>::Failure(valid.Error());
  return NfcResult<NdefMessage>::Success(std::move(message));
}

NfcResult<val> ConvertWrite(const NdefMessage& message, unsigned depth = 0) {
  if (depth > 16) return Failure<val>(ErrorCode::InvalidNdef, "Nested NDEF messages are too deep.");
  auto valid = EncodedNdefSize(message);
  if (!valid.Succeeded()) return NfcResult<val>::Failure(valid.Error());
  auto records = val::array();
  for (const auto& record : message) {
    auto platform = val::object();
    const auto type = Text(record.type);
    if (!record.id.empty()) platform.set("id", Text(record.id));
    if (record.tnf == NdefTnf::Empty) {
      platform.set("recordType", std::string("empty"));
    } else if (record.tnf == NdefTnf::WellKnown && type == "T") {
      auto text = DecodeTextRecord(record);
      if (!text.Succeeded()) return NfcResult<val>::Failure(text.Error());
      platform.set("recordType", std::string("text"));
      platform.set("lang", text.Value().language);
      platform.set("data", text.Value().text);
    } else if (record.tnf == NdefTnf::WellKnown && type == "U") {
      auto uri = DecodeUriRecord(record);
      if (!uri.Succeeded()) return NfcResult<val>::Failure(uri.Error());
      platform.set("recordType", std::string("url"));
      platform.set("data", uri.Value());
    } else if (record.tnf == NdefTnf::WellKnown && type == "Sp") {
      auto nested = DecodeNdef(record.payload);
      if (!nested.Succeeded()) return NfcResult<val>::Failure(nested.Error());
      auto converted = ConvertWrite(nested.Value(), depth + 1);
      if (!converted.Succeeded()) return converted;
      platform.set("recordType", std::string("smart-poster"));
      platform.set("data", converted.Value());
    } else if (record.tnf == NdefTnf::Media) {
      platform.set("recordType", std::string("mime"));
      platform.set("mediaType", type);
      platform.set("data", Buffer(record.payload));
    } else if (record.tnf == NdefTnf::Unknown) {
      platform.set("recordType", std::string("unknown"));
      platform.set("data", Buffer(record.payload));
    } else if (record.tnf == NdefTnf::AbsoluteUri && record.payload.empty()) {
      platform.set("recordType", std::string("absolute-url"));
      platform.set("data", type);
    } else if (record.tnf == NdefTnf::External || (depth && record.tnf == NdefTnf::WellKnown)) {
      platform.set("recordType", record.tnf == NdefTnf::External ? type : ":" + type);
      platform.set("data", Buffer(record.payload));
    } else {
      return Failure<val>(ErrorCode::Unsupported, "The browser cannot write this NDEF record without losing fields.");
    }
    if (!record.id.empty()) {
      auto encoder = val::global("TextEncoder").new_();
      auto encoded = encoder.call<val>("encode", platform["id"]);
      if (Copy(val::global("DataView").new_(encoded["buffer"])) != record.id) {
        return Failure<val>(ErrorCode::Unsupported, "The record identifier is not representable in Web NFC.");
      }
    }
    records.call<void>("push", platform);
  }
  auto output = val::object();
  output.set("records", records);
  return NfcResult<val>::Success(std::move(output));
}

struct Tap : std::enable_shared_from_this<Tap> {
  int id;
  bool writing;
  std::optional<NfcResult<val>> result;
  std::optional<CallbackCompletion<NfcResult<val>>> waiter;
  std::shared_ptr<ReaderReservation> reservation;

  ~Tap() {
    if (!result) HuxerUINfcWebAbort(id);
  }

  void Finish(int status, val value) {
    if (result) return;
    if (!status) {
      result = NfcResult<val>::Success(std::move(value));
    } else {
      ErrorCode code = ErrorCode::IoError;
      switch (status) {
        case 1: code = ErrorCode::UserActivationRequired; break;
        case 2: code = ErrorCode::PermissionDenied; break;
        case 3: code = ErrorCode::Unavailable; break;
        case 4: code = ErrorCode::UserCanceled; break;
        case 5: code = ErrorCode::InvalidNdef; break;
        case 6: code = ErrorCode::Backgrounded; break;
        default: break;
      }
      result = NfcResult<val>::Failure(Error(code, Text(value), writing && (status == 4 || status == 6 || status == 7)));
    }
    reservation.reset();
    if (auto observer = std::exchange(waiter, {})) observer->Complete(*result);
  }
};

std::weak_ptr<Tap> current_tap;
int next_id = 0;

NfcResult<std::shared_ptr<Tap>> Begin(bool writing, bool overwrite, const val& args) {
  if (!HuxerUINfcWebAvailable()) {
    return Failure<std::shared_ptr<Tap>>(ErrorCode::Unsupported, "Web NFC requires a supported top-level secure page.");
  }
  auto reservation = ReserveReader("NFC");
  if (!reservation) return Failure<std::shared_ptr<Tap>>(ErrorCode::Busy, "A Web NFC request is already pending.");
  auto tap = std::make_shared<Tap>();
  next_id = next_id == 0x7FFFFFFF ? 1 : next_id + 1;
  tap->id = next_id;
  tap->writing = writing;
  tap->reservation = std::move(reservation);
  current_tap = tap;
  HuxerUINfcWebStart(tap->id, writing, overwrite, args.as_handle());
  return NfcResult<std::shared_ptr<Tap>>::Success(std::move(tap));
}

Task<NfcResult<val>> Wait(std::shared_ptr<Tap> tap) {
  return AwaitCallback<NfcResult<val>>([tap = std::move(tap)](auto completion) -> Cancel {
    if (tap->result) completion.Complete(*tap->result);
    else tap->waiter = completion;
    return {};
  });
}

Task<NfcResult<NdefMessage>> Read(NfcResult<std::shared_ptr<Tap>> start) {
  if (!start.Succeeded()) co_return NfcResult<NdefMessage>::Failure(start.Error());
  auto result = co_await Wait(std::move(start).Value());
  if (!result.Succeeded()) co_return NfcResult<NdefMessage>::Failure(result.Error());
  co_return ConvertRead(result.Value());
}

Task<NfcResult<void>> Write(NfcResult<std::shared_ptr<Tap>> start) {
  if (!start.Succeeded()) co_return NfcResult<void>::Failure(start.Error());
  auto result = co_await Wait(std::move(start).Value());
  if (!result.Succeeded()) co_return NfcResult<void>::Failure(result.Error());
  co_return NfcResult<void>::Success();
}

} // namespace

extern "C" EMSCRIPTEN_KEEPALIVE void huxerui_nfc_web_complete(int id, int status, EM_VAL handle) {
  auto data = val::take_ownership(handle);
  if (auto tap = current_tap.lock(); tap && tap->id == id) tap->Finish(status, std::move(data));
}

void InstallPlatformReader(ApplicationContext&) {}

Task<NfcResult<std::vector<ReaderInfo>>> EnumeratePlatformReaders() {
  std::vector<ReaderInfo> readers;
  if (HuxerUINfcWebAvailable()) {
    readers.push_back({{"web-nfc"}, "Web NFC", ReaderKind::Browser, Availability::Unknown,
                       {Feature::NdefReadOnTap, Feature::NdefWriteOnTap}});
  }
  co_return NfcResult<std::vector<ReaderInfo>>::Success(std::move(readers));
}

NfcResult<std::shared_ptr<PlatformReader>> OpenPlatformReader(const ReaderOptions&) {
  return Failure<std::shared_ptr<PlatformReader>>(ErrorCode::Unsupported, "Web NFC exposes individual tap operations.");
}

Task<NfcResult<NdefMessage>> StartPlatformTapRead() { return Read(Begin(false, false, val::null())); }

Task<NfcResult<void>> StartPlatformTapWrite(NdefMessage message, NdefTapWritePolicy policy) {
  if (!HuxerUINfcWebAvailable()) {
    return Write(Failure<std::shared_ptr<Tap>>(ErrorCode::Unsupported, "Web NFC is unavailable on this page."));
  }
  auto encoded = ConvertWrite(message);
  if (!encoded.Succeeded()) return Write(NfcResult<std::shared_ptr<Tap>>::Failure(encoded.Error()));
  return Write(Begin(true, policy == NdefTapWritePolicy::OverwriteOrFormat, encoded.Value()));
}

} // namespace nfc::detail
