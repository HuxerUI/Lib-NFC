@preconcurrency import CoreNFC
import Foundation

/// Links the Swift adapter required by Core NFC host card emulation.
public enum NFCEmulationSupport {
    public static var adapterClass: AnyClass { HUXNFCEmulationBridge.self }
}

@objc(HUXNFCEmulationBridge)
@MainActor
public final class HUXNFCEmulationBridge: NSObject {
    private var worker: Task<Void, Never>?
    private var release: (() -> Void)?
    private var invalidate: (() -> Void)?
    private var linkGeneration = 0

    @objc(query:)
    public static func query(_ result: @escaping (Bool, String) -> Void) {
        guard #available(iOS 17.4, *), CardSession.isSupported else {
            result(false, "unsupported")
            return
        }
        Task { @MainActor in
            let eligible = await CardSession.isEligible
            result(true, NFCReaderSession.readingAvailable && eligible ? "ready" : "unavailable")
        }
    }

    @objc(startWithReady:command:linkEnded:closed:)
    public func start(
        ready: @escaping (String?) -> Void,
        command: @escaping (Data, @escaping (Data) -> Void) -> Void,
        linkEnded: @escaping () -> Void,
        closed: @escaping (String) -> Void
    ) {
        guard #available(iOS 17.4, *) else {
            ready("unsupported")
            return
        }
        worker = Task { @MainActor [self] in
            defer {
                worker = nil
                invalidate = nil
                let done = release
                release = nil
                done?()
            }
            guard CardSession.isSupported, NFCReaderSession.readingAvailable,
                  await CardSession.isEligible, !Task.isCancelled else {
                if !Task.isCancelled { ready("unavailable") }
                return
            }
            var started = false
            do {
                let session = try await CardSession()
                defer { session.invalidate() }
                invalidate = { session.invalidate() }
                try Task.checkCancellation()
                var presented = false
                for try await event in session.eventStream {
                    try Task.checkCancellation()
                    switch event {
                    case .sessionStarted:
                        started = true
                        ready(nil)
                    case .readerDetected:
                        if !presented {
                            try await session.startEmulation()
                            presented = true
                        }
                    case .readerDeselected:
                        linkGeneration += 1
                        linkEnded()
                        if presented {
                            presented = false
                            await session.stopEmulation(status: .success)
                        }
                    case .received(let apdu):
                        let generation = linkGeneration
                        command(apdu.payload) { [weak self] response in
                            Task { @MainActor in
                                guard let self, self.invalidate != nil, self.linkGeneration == generation else { return }
                                do {
                                    try await apdu.respond(response: response)
                                } catch CardSession.Error.transmissionError {
                                    try? await apdu.respond(response: response)
                                } catch {}
                            }
                        }
                    case .sessionInvalidated(let reason):
                        if started { closed(Self.code(reason)) }
                        else { ready(Self.code(reason)) }
                        return
                    @unknown default:
                        break
                    }
                }
                if !Task.isCancelled {
                    if started { closed("closed") }
                    else { ready("closed") }
                }
            } catch {
                if !Task.isCancelled {
                    let failure = (error as? CardSession.Error).map(Self.code) ?? "io"
                    if started { closed(failure) }
                    else { ready(failure) }
                }
            }
        }
    }

    @objc(closeWithReleased:)
    public func close(released: @escaping () -> Void) {
        guard let worker else {
            released()
            return
        }
        release = released
        linkGeneration += 1
        worker.cancel()
        invalidate?()
    }

    @available(iOS 17.4, *)
    private static func code(_ error: CardSession.Error) -> String {
        switch error {
        case .userInvalidated: return "user-canceled"
        case .maxSessionDurationReached: return "timeout"
        case .accessNotAccepted, .systemEligibilityFailed: return "permission"
        case .radioDisabled: return "disabled"
        case .systemNotAvailable: return "unavailable"
        case .invalidated, .emulationStopped: return "closed"
        default: return "io"
        }
    }
}
