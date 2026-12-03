# Lib-NFC API 与平台接入

应用注册 `huxerui::nfc::Install`，CMake 链接 `HuxerUI::NFC` 并包含 `<huxerui/nfc.h>`。mcpp 使用 `import NFC;`。卡模拟独立注册 `huxerui::nfc::card_emulation::Install`，可通过 `<huxerui/nfc_card_emulation.h>` 或模块使用。应用与库之间使用 HuxerUI 的 `Task`、`Result` 和 `Bytes`。

## 发现与标签操作

`EnumerateReadersAsync()` 返回可识别端点的快照。特性表示该端点能尝试哪些操作，具体标签的能力由 `Tag::GetInfo()` 报告。Web 的端点身份用于展示，浏览器在碰触时选择硬件和标签。可用性、授权和设备快照可能随时变化。

`OpenReaderSession()` 从前台窗口同步预留会话，`NextTagAsync()` 打开轮询并等待一个标签。会话可选择 NDEF、ISO 7816 或 ISO 15693 模式。同一应用同时只预留一个读写或卡模拟会话。标签只能由所属会话使用，释放后可以再次发现。相同标签可能再次出现，标识符只用于诊断，不能替代租约。

`QueryNdefStatusAsync()` 分别报告格式、可写状态和容量。容量是完整编码后的 NDEF 消息字节数。后端可能使用发现时取得的数据。写入前验证消息结构、已初始化的映射、可写状态和可知容量。写入成功后可再次读取验证。已格式化但没有消息的标签返回 `std::nullopt`，带空记录的消息正常返回。

ISO 7816 在语法有效的交换中返回完整的 `SW1/SW2`，包括非 `9000` 的状态。需要后续命令时由调用方发送。ISO 15693 使用已取得标签的地址，支持标准单块与扩展单块操作。写前读取块大小，数据须覆盖一个完整块。厂商命令和射频帧留给专用适配器。

## 生命周期

| 事件 | 调用语义 |
| --- | --- |
| Task 被取消 | HuxerUI 停止交付该 Task 的结果。取消已提交的标签请求会关闭其租约，Core NFC 在需要撤销底层 I/O 时也会结束读写会话。 |
| 显式关闭 | `Close()` 立即结束逻辑会话。再次预留设备前，等待 `WaitReleasedAsync()` 返回的 `Task<void>` 完成。 |
| 标签移开或被重置 | 旧租约失效，返回 `TagLost` 或 `TagReset`。平台可能在下一次 I/O 时才报告。 |
| 退后台或关闭窗口 | 活跃等待分别收到 `Backgrounded` 或 `SessionClosed`。回到前台后重新开始。 |
| 系统关闭界面、超时或读写器断开 | 活跃时返回可判定的原因。断开后重新枚举。 |
| 写入结果未知 | 仍在等待的调用通过 `effect_unknown` 得知标签可能已改变。应用应重新读取验证再决定是否重试。 |

PC/SC 使用独占连接保护连续 APDU 的卡片状态。底层若仍在执行命令，会话释放需要等待驱动返回。取消状态等待和取消已发送的 APDU 是两种不同的操作。[WinSCard 事务](https://learn.microsoft.com/en-us/windows/win32/api/winscard/nf-winscard-scardbegintransaction) · [pcsc-lite API](https://pcsclite.apdu.fr/api/group__API.html)

## 平台能力

| 平台 | 标签读写实现 | 运行条件 |
| --- | --- | --- |
| Android | 内置 reader mode，支持 NDEF 状态、读写、ISO 7816 和 ISO 15693。 | 库 Manifest 合并 `android.permission.NFC`，硬件可选。会话绑定创建它的 Activity。 |
| iOS | Core NFC NDEF 或协议会话，支持 NDEF 状态、读写、ISO 7816 和 ISO 15693。 | Xcode 宿主链接 `CoreNFC.framework`，启用 NFC Tag Reading，以签名与 provisioning 配置 `com.apple.developer.nfc.readersession.formats`。在 `Info.plist` 提供 `NFCReaderUsageDescription`，使用 ISO 7816 时填写 `com.apple.developer.nfc.readersession.iso7816.select-identifiers`。 |
| Windows | WinSCard，识别非接触读写器。支持 APDU 与受支持的 NFC Forum Type 4 NDEF 映射。 | 需要 Smart Card 服务和兼容驱动。只有 NFP 接口的内置读写器需要专门适配。 |
| macOS | 系统 PC/SC，支持 APDU 与受支持的 Type 4 NDEF 映射。 | 使用系统可见的非接触读写器。沙盒应用须签入 `com.apple.security.smartcard`。 |
| Linux | pcsc-lite，支持 APDU 与受支持的 Type 4 NDEF 映射。 | 构建时安装 pcsc-lite 开发头文件，运行时使用 pcscd 和相应驱动。Flatpak 须允许 `--socket=pcsc`。 |
| Web | `NDEFReader` 的单次读取和碰触写入。 | 例如 Android Chrome。要求安全顶层页面和可信用户动作，在可见页面中碰触标签。浏览器不提供容量、可写状态查询或定向标签句柄。 |

桌面先根据系统报告的非接触接口名称识别端点，NDEF 只接受短偏移 Type 4 映射。ISO 15693 的桌面扩展需要具体驱动适配。macOS 与 Linux 的系统智能卡接口可用于各自支持的外接读写器。[NFC Forum Type 4 Tag](https://nfc-forum.org/build/specifications/type-4-tag-specification/) · [macOS Smart Card entitlement](https://developer.apple.com/documentation/bundleresources/entitlements/com.apple.security.smartcard?changes=l_8&language=objc) · [Flatpak 权限](https://docs.flatpak.org/en/latest/flatpak-command-reference.html)

定向写入只支持已格式化标签。Web 两种写入策略都允许浏览器格式化兼容空白标签，`FillOrFormat` 保留已有 NDEF 记录。Web 权限拒绝与标签非空有时得到同一种浏览器错误，C++ 以保守的失败报告交付。永久锁定和后台系统标签分发留在宿主或专用接口中。[Web NFC](https://w3c-cg.github.io/web-nfc/) · [Apple 后台读标签](https://developer.apple.com/documentation/corenfc/adding-support-for-background-tag-reading)

## 卡模拟

`StartAsync()` 在前台窗口准备系统会话与路由。返回成功时可等待读卡器，射频链接在平台检测到对端后建立。应用通过 `Callbacks::on_command` 返回 APDU 响应，可通过 `Callbacks::on_link_ended` 清理链路状态。退后台、显式关闭或系统超时会取消处理器。`WaitClosedAsync()` 在路由释放后完成，系统终止时返回原因。对端的时限可能短于库的 750 ms 处理时限。只接收 `Options::aids` 内的完整 AID，宿主的系统声明决定路由范围。

Android 宿主配置由 `android.permission.BIND_NFC_SERVICE` 保护的 `org.huxerui.lib.nfc.NfcHostApduService`，将可选 HCE 功能与实际 AID 放入应用包。例：

```xml
<service android:name="org.huxerui.lib.nfc.NfcHostApduService"
         android:exported="true"
         android:permission="android.permission.BIND_NFC_SERVICE">
    <intent-filter>
        <action android:name="android.nfc.cardemulation.action.HOST_APDU_SERVICE" />
    </intent-filter>
    <meta-data android:name="android.nfc.cardemulation.host_apdu_service"
               android:resource="@xml/nfc_aids" />
</service>
```

`nfc_aids.xml` 使用 Android 的 `host-apdu-service`、`aid-group` 与 `aid-filter`。宿主须使用自己的 AID。这个库只接收其前台模拟会话的命令。[Android HCE](https://developer.android.com/develop/connectivity/nfc/hce)

iOS HCE 使用配套的 `platform/ios/NFC` Swift Package 产品。宿主链接该产品，必要时在启动时引用 `NFCEmulationSupport.adapterClass`，并在 `Info.plist` 的 `HuxerUINFCHostCardAIDs` 列出十六进制大写 AID。签名须包含 Apple 批准的 HCE entitlement 和允许的 AID 前缀，并满足 Core NFC 的机型、系统、地区和资格检查。Windows、macOS、Linux 的 PC/SC 与 Web 端点不提供本地 HCE。[Apple CardSession](https://developer.apple.com/documentation/corenfc/cardsession) · [Apple HCE 资格](https://developer.apple.com/support/hce-transactions-in-apps/)

## 示例

`examples/preview` 提供 NDEF 读写与 Type 4 SELECT APDU。前台平台用同一标签租约写入并读回，Web 在独立的可信用户动作中启动一次碰触操作。示例通过 SDK 的 `TaskScope` 和 `State` 更新界面。
