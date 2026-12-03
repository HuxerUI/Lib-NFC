#include "../src/nfc_platform.h"

#include <deque>
#include <iostream>
#include <stdexcept>

#include <huxerui/huxerui.h>

using namespace huxerui;
using namespace huxerui::nfc;
namespace nfc_detail = huxerui::nfc::detail;

namespace {

void Check(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

Bytes Binary(std::initializer_list<unsigned> input) {
  Bytes bytes;
  for (auto byte : input) bytes.push_back(std::byte(byte));
  return bytes;
}

void Codec() {
  auto text = MakeTextRecord("NFC 标签", "zh-CN");
  auto uri = MakeUriRecord("https://www.example.com/setup");
  Check(text.Succeeded() && uri.Succeeded(), "Construction of standard records failed.");
  Check(uri.Value().payload.front() == std::byte{2}, "URI compression selected the wrong prefix.");
  NdefMessage source{std::move(text).Value(), std::move(uri).Value(),
                     {NdefTnf::Unknown, {}, Binary({1, 2}), Bytes(256, std::byte{0x55})}};
  auto encoded = nfc_detail::EncodeNdef(source);
  auto size = EncodedNdefSize(source);
  Check(encoded.Succeeded() && size.Succeeded() && encoded.Value().size() == size.Value(),
        "The size and encoder must agree.");
  auto decoded = nfc_detail::DecodeNdef(encoded.Value());
  Check(decoded.Succeeded() && decoded.Value().size() == 3, "Message did not round-trip.");
  Check(DecodeTextRecord(decoded.Value()[0]).Value().text == "NFC 标签", "Text did not round-trip.");
  Check(DecodeUriRecord(decoded.Value()[1]).Value() == "https://www.example.com/setup", "URI did not round-trip.");
  Check(decoded.Value()[2].id == source[2].id && decoded.Value()[2].payload == source[2].payload,
        "The long record ID and payload must be retained.");
  auto chunks = nfc_detail::DecodeNdef(Binary({0xB5, 0, 1, 0xAA, 0x56, 0, 1, 0xBB}));
  Check(chunks.Succeeded() && chunks.Value()[0].payload == Binary({0xAA, 0xBB}), "Chunked record did not reassemble.");
  Check(!nfc_detail::DecodeNdef(Binary({0xB5, 0, 1, 0xAA, 0x55, 0, 1, 0xBB})).Succeeded(),
        "A continuation with a standalone TNF was accepted.");
  Check(!nfc_detail::DecodeNdef(Binary({0xC5, 0, 255, 255, 255, 255})).Succeeded(),
        "A truncated long record was accepted.");
  Check(!nfc_detail::DecodeNdef(Binary({0xD8, 0, 0, 0})).Succeeded(), "An Empty record with the ID flag was accepted.");
  NdefRecord utf16{NdefTnf::WellKnown, Binary({'T'}), {}, Binary({0x82, 'e', 'n', 0xFF, 0xFE, 0x3D, 0xD8, 0x00, 0xDE})};
  Check(DecodeTextRecord(utf16).Value().text == "😀", "UTF-16LE surrogate pair did not decode.");
  Check(!MakeTextRecord("\xC0\x80", "en").Succeeded(), "Invalid UTF-8 was accepted.");
  Check(nfc_detail::IsCommandApdu(Binary({0, 0xA4, 4, 0, 2, 1, 2, 0})), "A short Case 4 APDU was rejected.");
  Check(nfc_detail::IsCommandApdu(Binary({0, 0xA4, 4, 0, 0, 0, 1, 2, 0, 0})), "An extended Case 4 APDU was rejected.");
  Check(!nfc_detail::IsCommandApdu(Binary({0, 0xA4, 4, 0, 0, 1})), "A truncated APDU was accepted.");
  const auto response = nfc_detail::DecodeApdu(Binary({0x11, 0x6A, 0x82}));
  Check(response.Succeeded() && response.Value().sw1 == 0x6A && response.Value().sw2 == 0x82 &&
        response.Value().data == Binary({0x11}), "Tag response status words must be preserved.");
}

class TestHost final : public Runtime, public UiWindow {
public:
  TestHost() : Runtime([this](auto work) { work_.push_back(std::move(work)); }) {}

  ~TestHost() override {
    UiWindow::Retire();
    Runtime::Retire();
  }

  void Start(const Application& application) {
    InitializeApplication(application, LaunchActivation{}, ApplicationLifecycleState::Active);
    InitializeWindow(*this, application.root_factory, application.options.window,
                     std::nullopt, WindowLifecycleState::Active);
    SetWindowMetrics({.viewport = {320, 240}});
    BuildFrame();
    Drain();
  }

  void Drain() {
    int budget = 200;
    while (!work_.empty() && budget-- > 0) {
      auto next = std::move(work_.front());
      work_.pop_front();
      next();
    }
    Check(budget > 0, "The task queue did not settle.");
  }

  void OnRuntimeStopped() override {}
  void RequestFrameAt(double) override {}
  double Now() const noexcept override { return 0; }
  FontMetrics Metrics(const Font&) override { return {}; }
  TextRunMetrics MeasureRun(std::string_view, const TextStyle&, const TextShapingOptions&) override { return {}; }
  TextLayoutMetrics MeasureText(const AttributedText&, const TextStyle&, float, const TextLayoutOptions&) override {
    return {};
  }
  std::function<void()> ScheduleTimerAt(std::chrono::steady_clock::time_point, std::function<void()>) override {
    return [] {};
  }

private:
  std::deque<std::function<void()>> work_;
};

class TestTag final : public nfc_detail::PlatformTag {
public:
  TagInfo Info() const override { return {{Feature::NdefWrite, Feature::NdefStatus}, {}, {}, {}}; }

  nfc_detail::Cancel Execute(nfc_detail::Request input, nfc_detail::Completion<nfc_detail::Response> complete) override {
    request = std::move(input);
    awaiting = std::move(complete);
    return [this] { ++canceled; };
  }

  void Close() noexcept override { ++closed; }

  std::optional<nfc_detail::Request> request;
  nfc_detail::Completion<nfc_detail::Response> awaiting;
  int canceled = 0;
  int closed = 0;
};

class TestReader final : public nfc_detail::PlatformReader {
public:
  nfc_detail::Cancel Discover(nfc_detail::Completion<std::shared_ptr<nfc_detail::PlatformTag>> complete) override {
    discovery = std::move(complete);
    return [this] { ++canceled; };
  }

  void Close(std::function<void()> completion) noexcept override { released = std::move(completion); }
  void OnClosed(std::function<void(NfcError)> handler) override { closed = std::move(handler); }

  nfc_detail::Completion<std::shared_ptr<nfc_detail::PlatformTag>> discovery;
  std::function<void()> released;
  std::function<void(NfcError)> closed;
  int canceled = 0;
};

struct Scenario {
  std::shared_ptr<TestReader> platform = std::make_shared<TestReader>();
  std::optional<TaskScope> tasks;
  std::optional<ReaderSession> session;
  std::optional<Tag> tag;
};

Scenario* current = nullptr;

View App() {
  current->tasks = UseTaskScope();
  Lifecycle([] {
    (void)current->tasks->Launch([]() -> Task<void> {
      auto started = OpenReaderSession();
      Check(started.Succeeded(), "The test reader was not reserved.");
      current->session = std::move(started).Value();
      auto found = co_await current->session->NextTagAsync();
      Check(found.Succeeded(), "The test tag was not acquired.");
      current->tag = std::move(found).Value();
    });
  });
  return {};
}

void LifecycleContract() {
  Scenario scenario;
  current = &scenario;
  const Application application{App, {.show_debug_overlay = false, .application_hooks = {nfc::Install}}};
  TestHost host;
  host.Start(application);
  Check(scenario.session.has_value() && bool(scenario.platform->discovery), "Discovery did not start.");
  auto tag = std::make_shared<TestTag>();
  std::exchange(scenario.platform->discovery, {})(
      NfcResult<std::shared_ptr<nfc_detail::PlatformTag>>::Success(tag));
  host.Drain();
  Check(scenario.tag.has_value(), "Discovery did not transfer the tag lease.");

  bool delivered = false;
  auto pending = scenario.tasks->Launch([&]() -> Task<void> {
    auto record = MakeUriRecord("https://example.com");
    NdefMessage message;
    message.push_back(std::move(record).Value());
    (void)co_await scenario.tag->WriteNdefAsync(std::move(message));
    delivered = true;
  });
  host.Drain();
  Check(tag->request && tag->request->kind == nfc_detail::RequestKind::WriteNdef, "The request was not submitted.");
  pending.Cancel();
  host.Drain();
  Check(tag->canceled == 1 && tag->closed == 1, "Cancellation must close exactly one tag lease.");
  std::exchange(tag->awaiting, {})(NfcResult<nfc_detail::Response>::Success(std::monostate{}));
  host.Drain();
  Check(!delivered, "A late write response resumed a canceled Task.");

  bool closed = false;
  bool released = false;
  bool busy = false;
  (void)scenario.tasks->Launch([&]() -> Task<void> {
    auto found = co_await scenario.session->NextTagAsync();
    closed = !found.Succeeded() && found.Error().code == ErrorCode::SessionClosed;
    co_await scenario.session->WaitReleasedAsync();
    released = true;
  });
  host.Drain();
  scenario.session->Close();
  (void)scenario.tasks->Launch([&]() -> Task<void> {
    auto restart = OpenReaderSession();
    busy = !restart.Succeeded() && restart.Error().code == ErrorCode::Busy;
    co_return;
  });
  host.Drain();
  Check(closed && busy && !released, "Logical closure and platform release must be separate.");
  std::exchange(scenario.platform->released, {})();
  host.Drain();
  Check(released, "The platform release did not resume the observer.");

  bool backgrounded = false;
  (void)scenario.tasks->Launch([&]() -> Task<void> {
    auto restart = OpenReaderSession();
    Check(restart.Succeeded(), "A released reader must be reservable again.");
    scenario.session = std::move(restart).Value();
    auto found = co_await scenario.session->NextTagAsync();
    backgrounded = !found.Succeeded() && found.Error().code == ErrorCode::Backgrounded;
  });
  host.Drain();
  host.UpdateApplicationLifecycleState(ApplicationLifecycleState::Background);
  host.Drain();
  Check(backgrounded, "Backgrounding must settle the discovery with its own error.");
  std::exchange(scenario.platform->released, {})();
  host.Drain();
  current = nullptr;
}

} // namespace

namespace huxerui::nfc::detail {
void InstallPlatformReader(ApplicationContext&) {}
Task<NfcResult<std::vector<ReaderInfo>>> EnumeratePlatformReaders() {
  co_return NfcResult<std::vector<ReaderInfo>>::Success({});
}
NfcResult<std::shared_ptr<PlatformReader>> OpenPlatformReader(const ReaderOptions&) {
  return NfcResult<std::shared_ptr<PlatformReader>>::Success(current->platform);
}
} // namespace nfc::detail

int main() {
  try {
    Codec();
    LifecycleContract();
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
