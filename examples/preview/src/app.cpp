#include <huxerui/huxerui.h>
#include <huxerui/nfc.h>

#include <cstdio>
#include <span>

using namespace huxerui;
using namespace huxerui::nfc;

namespace {

constexpr std::string_view setup_uri = "https://example.com/setup";

std::string Describe(const NfcError& error) {
  if (error.effect_unknown) return error.message + " The tag may have changed. Read it before retrying.";
  return error.message;
}

std::string Describe(const NdefMessage& message) {
  for (const auto& record : message) {
    auto uri = DecodeUriRecord(record);
    if (uri.Succeeded()) return uri.Value();
    auto text = DecodeTextRecord(record);
    if (text.Succeeded()) return text.Value().text;
  }
  return std::to_string(message.size()) + " NDEF record(s)";
}

Task<void> ReadOrWriteTag(ReaderSession session, bool write, State<std::string> status) {
  auto found = co_await session.NextTagAsync();
  if (!found.Succeeded()) {
    status = Describe(found.Error());
    co_return;
  }
  auto tag = std::move(found).Value();
  auto mapping = co_await tag.QueryNdefStatusAsync();
  if (!mapping.Succeeded()) {
    status = Describe(mapping.Error());
    co_return;
  }
  if (mapping.Value().format != NdefFormat::Formatted) {
    status = std::string("The tag has no recognized NDEF mapping.");
    co_return;
  }
  if (write) {
    auto record = MakeUriRecord(setup_uri);
    if (!record.Succeeded()) {
      status = Describe(record.Error());
      co_return;
    }
    NdefMessage message;
    message.push_back(std::move(record).Value());
    auto written = co_await tag.WriteNdefAsync(std::move(message));
    if (!written.Succeeded()) {
      status = Describe(written.Error());
      co_return;
    }
  }
  auto read = co_await tag.ReadNdefAsync();
  if (!read.Succeeded()) {
    status = write ? "Write completed. Readback failed: " + Describe(read.Error()) : Describe(read.Error());
    co_return;
  }
  std::string content = read.Value() ? Describe(*read.Value()) : "No NDEF message";
  if (mapping.Value().capacity_bytes) content += " · " + std::to_string(*mapping.Value().capacity_bytes) + " byte capacity";
  if (mapping.Value().writable) content += *mapping.Value().writable ? " · writable" : " · read-only";
  status = std::move(content);
}

Task<void> SelectApplication(ReaderSession session, State<std::string> status) {
  auto found = co_await session.NextTagAsync();
  if (!found.Succeeded()) {
    status = Describe(found.Error());
    co_return;
  }
  auto tag = std::move(found).Value();
  constexpr unsigned char select[] = {
      0x00, 0xA4, 0x04, 0x00, 0x07, 0xD2, 0x76, 0x00, 0x00, 0x85, 0x01, 0x01, 0x00,
  };
  const auto bytes = std::as_bytes(std::span(select));
  auto response = co_await tag.TransmitApduAsync(Bytes(bytes.begin(), bytes.end()));
  if (!response.Succeeded()) {
    status = Describe(response.Error());
    co_return;
  }
  const auto& value = response.Value();
  char word[5]{};
  std::snprintf(word, sizeof(word), "%02X%02X", static_cast<unsigned>(value.sw1), static_cast<unsigned>(value.sw2));
  status = value.sw1 == 0x90 && value.sw2 == 0
      ? std::string("NDEF application selected · SW ") + word
      : std::string("SELECT response · SW ") + word;
}

void StartReaderAction(TaskScope tasks, const std::shared_ptr<TaskHandle>& request, State<std::string> status,
                 ReaderMode mode, bool write) {
  request->Cancel();
  auto opened = OpenReaderSession({.reader = std::nullopt, .mode = mode});
  if (!opened.Succeeded()) {
    status = Describe(opened.Error());
    return;
  }
  status = std::string(mode == ReaderMode::Iso7816 ? "Present a Type 4 tag." : "Present one NDEF tag.");
  auto session = std::move(opened).Value();
  *request = tasks.Launch(mode == ReaderMode::Iso7816 ? SelectApplication(std::move(session), status)
                                                      : ReadOrWriteTag(std::move(session), write, status));
}

} // namespace

View App() {
  auto status = UseState(std::string("Choose an NFC operation."));
  auto tasks = UseTaskScope();
  const std::shared_ptr<TaskHandle> request = UseState(std::make_shared<TaskHandle>());

  return Column {
      Text("NFC Preview"),
      Text(static_cast<std::string>(status)),
      Button("Check readers").OnClick([=] {
        (void)tasks.Launch([status]() -> Task<void> {
          auto result = co_await EnumerateReadersAsync();
          if (!result.Succeeded()) status = Describe(result.Error());
          else if (result.Value().empty()) status = std::string("No NFC reader found.");
          else {
            std::string names;
            for (const auto& reader : result.Value()) {
              if (!names.empty()) names += ", ";
              names += reader.display_name;
              if (reader.availability == Availability::Disabled) names += " (disabled)";
              if (reader.availability == Availability::NotConfigured) names += " (configuration required)";
            }
            status = std::move(names);
          }
        });
      }),
#if defined(__EMSCRIPTEN__)
      Button("Read NDEF on tap").OnClick([=] {
        request->Cancel();
        auto read = ReadNdefOnTap();
        status = std::string("Present one NDEF tag.");
        *request = tasks.Launch([read = std::move(read), status]() mutable -> Task<void> {
          auto result = co_await std::move(read);
          status = result.Succeeded() ? Describe(result.Value()) : Describe(result.Error());
        });
      }),
      Button("Write or format a blank tag").OnClick([=] {
        request->Cancel();
        auto record = MakeUriRecord(setup_uri);
        if (!record.Succeeded()) {
          status = Describe(record.Error());
          return;
        }
        NdefMessage message;
        message.push_back(std::move(record).Value());
        auto write = WriteNdefOnTap(std::move(message), NdefTapWritePolicy::FillOrFormat);
        status = std::string("Present one empty or unformatted tag.");
        *request = tasks.Launch([write = std::move(write), status]() mutable -> Task<void> {
          auto result = co_await std::move(write);
          status = result.Succeeded() ? std::string("NDEF write completed.") : Describe(result.Error());
        });
      }),
#else
      Button("Read NDEF").OnClick([=] { StartReaderAction(tasks, request, status, ReaderMode::Ndef, false); }),
      Button("Write example URI and read back").OnClick([=] { StartReaderAction(tasks, request, status, ReaderMode::Ndef, true); }),
      Button("Select Type 4 NDEF application").OnClick([=] { StartReaderAction(tasks, request, status, ReaderMode::Iso7816, false); }),
#endif
      Button("Cancel").OnClick([=] {
        request->Cancel();
        status = std::string("Canceled. If a write started, read the tag before retrying.");
      }),
  }.With(Padding(20.0F), Spacing(12.0F));
}

const Application application{
    App,
    {
        .window = {
            .title = "NFC Preview",
        },
        .application_hooks = {huxerui::nfc::Install},
    }
};
