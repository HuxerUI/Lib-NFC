# Lib-NFC

Lib-NFC is a C++ NFC library for [HuxerUI](https://github.com/HuxerUI/HuxerUI) applications. It provides foreground
reader discovery, NDEF reading and writing, ISO 7816 APDU exchange, ISO 15693 block I/O, and host card emulation on
supported devices. The public CMake target is `HuxerUI::NFC`, and the C++ namespace is `huxerui::nfc`.

## Integration

Use CMake 3.20 or later and a HuxerUI SDK that provides `huxerui_use_library()`. Load the SDK with
`find_package(HuxerUI CONFIG REQUIRED)` if your project has yet to load it. After creating your application target,
choose one of the following forms. Replace `my_app` with your target name.

### Git tag

Configure with `-DLIB_NFC_TAG=<tag>`, using a tag that contains the library. Pass the plain tag name without the
`refs/tags/` prefix. [Lib-NFC tags](https://github.com/HuxerUI/Lib-NFC/tags)

```cmake
huxerui_use_library(my_app
    TARGET HuxerUI::NFC
    URL "https://github.com/HuxerUI/Lib-NFC.git"
    TAG "${LIB_NFC_TAG}"
)
```

### Git commit

Configure with `-DLIB_NFC_COMMIT=<sha>`, using the full 40-character SHA of a commit containing the library.
This form also works for revisions without a release tag.

```cmake
huxerui_use_library(my_app
    TARGET HuxerUI::NFC
    URL "https://github.com/HuxerUI/Lib-NFC.git"
    COMMIT "${LIB_NFC_COMMIT}"
)
```

An HTTPS `URL` takes exactly one of `TAG` or `COMMIT`.

### Local checkout

Point `PATH` to the Lib-NFC root directory. This example assumes a checkout beside your application.

```cmake
huxerui_use_library(my_app
    TARGET HuxerUI::NFC
    PATH "${CMAKE_CURRENT_SOURCE_DIR}/../Lib-NFC"
)
```

For the CMake workflow, include [`<huxerui/nfc.h>`](include/huxerui/nfc.h). Applications using mcpp and C++ modules
can use `import NFC;`.

## Quick start

Register `nfc::Install` in `AppOptions::application_hooks`. Put the following in a codegen-enabled application source.
The button starts a foreground reader session and displays the number of records on the next NDEF tag.

```cpp
#include <huxerui/huxerui.h>
#include <huxerui/nfc.h>

#include <string>
#include <utility>

using namespace huxerui;

Task<void> ReadTag(nfc::ReaderSession session, State<std::string> status) {
    auto found = co_await session.NextTagAsync();
    if (!found.Succeeded()) {
        status = found.Error().message;
        co_return;
    }

    auto tag = std::move(found).Value();
    auto read = co_await tag.ReadNdefAsync();
    if (!read.Succeeded()) {
        status = read.Error().message;
        co_return;
    }

    const auto& message = read.Value();
    status = message ? std::to_string(message->size()) + " NDEF record(s)" : "No NDEF message";
}

[[huxerui::composable]]
View NdefReader() {
    auto tasks = UseTaskScope();
    auto status = UseState(std::string{"Ready"});
    return Column {
        Button("Read NDEF").OnClick([tasks, status] {
            auto opened = nfc::OpenReaderSession();
            if (!opened.Succeeded()) {
                status = opened.Error().message;
                return;
            }
            status = std::string{"Present an NDEF tag."};
            tasks.Launch(ReadTag(std::move(opened).Value(), status));
        }),
        Text(status),
    };
}

View App() { return NdefReader(); }

const Application application{App, {.application_hooks = {nfc::Install}}};
```

Use `EnumerateReadersAsync()` to inspect available readers and their features. Use `Tag::GetInfo()` for the selected tag
and `QueryNdefStatusAsync()` to check its NDEF format, write access, and capacity when reported. The
[reader API](include/huxerui/nfc.h) also shows how to write and verify NDEF, exchange an ISO 7816 APDU, and read on
the Web.

Keep the reader session alive while using its tag. After explicitly closing a reader session, await
`WaitReleasedAsync()` before opening a new one. If an interrupted write may have changed the tag, read it again before
retrying. The [integration guide](docs/design/nfc-api.md#生命周期) describes cancellation, backgrounding, tag removal,
and reader disconnection.

## Platform support

| Platform | Reader and operations | Host requirements |
| --- | --- | --- |
| Android | Built-in NFC reader mode with NDEF read, write, and status, ISO 7816, and ISO 15693 | NFC hardware and an enabled adapter. The library manifest declares `android.permission.NFC`. |
| iOS | Core NFC with NDEF read, write, and status, ISO 7816, and ISO 15693 | Enable NFC Tag Reading in the signed host app and add `NFCReaderUsageDescription`. For ISO 7816, declare the permitted application identifiers. |
| Windows | WinSCard with ISO 7816 and supported Type 4 NDEF read, write, and status | A compatible contactless PC/SC reader and driver, with the Smart Card service running. |
| macOS | System PC/SC with ISO 7816 and supported Type 4 NDEF read, write, and status | A compatible contactless reader. Sandboxed apps require the `com.apple.security.smartcard` entitlement. |
| Linux | pcsc-lite with ISO 7816 and supported Type 4 NDEF read, write, and status | Build with pcsc-lite development headers. At runtime, use `pcscd` and a compatible reader and driver. |
| Web | Web NFC with one-shot NDEF read and write on tap | A browser with `NDEFReader` and a visible, secure top-level page. Invoke `ReadNdefOnTap()` or `WriteNdefOnTap()` directly from a trusted user action. |

Desktop support depends on the contactless interface presented by the reader and its driver. Web NFC lets the browser
select the tag and provides no capacity or write-access query. Reader-session writes require an existing NDEF mapping.
Both Web write policies allow the browser to format a compatible blank tag. The policy controls whether existing
records may be replaced. Permanent locking and background tag discovery are outside the public API.

### Host card emulation

Include [`<huxerui/nfc_card_emulation.h>`](include/huxerui/nfc_card_emulation.h) and register
`nfc::card_emulation::Install` in the host application. Call `QueryCapabilitiesAsync()` before attempting to start
emulation. `StartAsync()` prepares a foreground route and returns a session that owns your APDU callbacks.
Keep the session alive while serving a reader. Use `Close()` and `WaitClosedAsync()` to stop and observe route release.
Reader and emulation sessions share a single reservation.

Android requires the host APDU service and AID declarations. iOS requires the NFC Swift product, approved Apple
entitlements, and eligible hardware and system configuration. See the [host setup guide](docs/design/nfc-api.md#卡模拟)
for the Android service declaration and iOS settings.

## Preview and tests

The [preview application](examples/preview) demonstrates NDEF read and write, capacity and write-access checks, and a
Type 4 SELECT APDU. On Web it uses the separate tap API. From a checkout, run the preview for a platform supported by
your SDK and host toolchain. For example, on macOS with a PC/SC reader:

```sh
cd examples/preview
huxerui run macos --config debug
```

Build and run the NFC codec and session contract tests from the repository root with an installed HuxerUI SDK:

```sh
cmake -S . -B build/tests -G Ninja \
    -DHUXERUI_HOME=/path/to/huxerui-sdk \
    -DHUXERUI_NFC_BUILD_TESTS=ON \
    -DCMAKE_BUILD_TYPE=Debug
cmake --build build/tests
ctest --test-dir build/tests --output-on-failure
```

## License

Lib-NFC is distributed under the [MIT License](LICENSE).
