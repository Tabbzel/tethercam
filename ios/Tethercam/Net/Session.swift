import AVFoundation
import Foundation
import UIKit

/// Device side of the Tethercam protocol (docs/PROTOCOL.md, DESIGN.md "Session state machine").
/// All state lives on `queue`; capture and encoding run on their own queues and hop back here.
final class Session: @unchecked Sendable {
    struct Stats: Sendable {
        var connected = false
        var streaming = false
        var width = 0
        var height = 0
        var fps = 0.0
        var mbps = 0.0
        var message = "Waiting for PC"
        var transport = ""  // "USB" or "Wi-Fi" while connected
        var wifiState = ""  // Wi-Fi listener problem to show, empty when fine or off
    }

    let camera = CameraController()
    /// The on-screen camera preview.
    let preview = VideoPreviewRenderer()
    private let keepAlive = BackgroundKeepAlive()
    private let queue = DispatchQueue(label: "tethercam.session")
    private lazy var server = Server(queue: queue)
    private let encoder = H264Encoder()
    private var parser = StreamParser()

    // Requested by the host (or picked on the phone); the lens is remembered across launches.
    private static let cameraKey = "selectedCamera"
    private static let qualityKey = "captureQuality"
    private var quality = CaptureQuality(rawValue: UInt8(clamping: UserDefaults.standard.integer(forKey: Session.qualityKey))) ?? .auto
    var onQualityChange: ((CaptureQuality) -> Void)?
    private var cameraId: UInt8 = UInt8(clamping: UserDefaults.standard.integer(forKey: Session.cameraKey)) {
        didSet { UserDefaults.standard.set(Int(cameraId), forKey: Session.cameraKey) }
    }
    private static let mirrorKey = "mirror"
    private static let dimKey = "dimPreview"
    // Cinematic Video (iOS 26+): the host turns it on and sets the simulated aperture (f-number).
    private static let cinematicKey = "cinematicEnabled"
    private static let cinematicApertureKey = "cinematicAperture"
    private var cinematicWanted = UserDefaults.standard.bool(forKey: Session.cinematicKey) {
        didSet { UserDefaults.standard.set(cinematicWanted, forKey: Session.cinematicKey) }
    }
    private var cinematicAperture = Float(UserDefaults.standard.double(forKey: Session.cinematicApertureKey)) {
        didSet { UserDefaults.standard.set(Double(cinematicAperture), forKey: Session.cinematicApertureKey) }
    }
    /// Last mirror choice, made on the phone or the PC; nil until there is one (the PC's applies).
    private var savedMirror: Bool? = UserDefaults.standard.object(forKey: Session.mirrorKey) as? Bool
    private var mirror = UserDefaults.standard.bool(forKey: Session.mirrorKey) {
        didSet {
            savedMirror = mirror
            UserDefaults.standard.set(mirror, forKey: Session.mirrorKey)
        }
    }
    private var rotation: UInt16 = 0
    private var format = (width: UInt16(1920), height: UInt16(1080), fps: UInt16(30))
    private var requestedBitrate: UInt32 = 0
    private var streaming = false
    private var paused = false
    private var thermalLimited = false
    // Background streaming state (all on `queue`).
    private var inBackground = false
    private var pipActive = false
    private var captureInterrupted = false
    private var pauseGeneration = 0

    // Wi-Fi (M11): opt-in; PCs pair by handing over a key while connected by USB.
    let pairings = WifiPairings()
    private static let wirelessKey = "wirelessEnabled"
    private var wireless = UserDefaults.standard.bool(forKey: Session.wirelessKey)
    private var pendingOffer: (hostId: Data, key: Data, name: String)?  // offered over USB while Wireless was off
    /// Called on the main queue when the paired PCs change.
    var onPairingsChange: (([WifiPairings.Host]) -> Void)?

    // Output state.
    private var configSent = false
    private var captureGeneration = 0
    private var lastParameterSets = Data()
    private var dropUntilKeyframe = false
    private var heartbeatTimer: DispatchSourceTimer?
    private var windowStart = Date()
    private var windowBytes = 0
    private var windowFrames = 0
    private var stats = Stats()

    /// Called on the main queue whenever the stats change.
    var onStats: ((Stats) -> Void)?
    /// Called on the main queue when the host changes lens or the dim option.
    var onRemoteChange: ((UInt8, Bool) -> Void)?
    /// Called on the main queue when the host changes mirroring.
    var onRemoteMirror: ((Bool) -> Void)?

    private static let backpressureSeconds = 0.25

    // Read on the capture queue, written on `queue`: frames are only encoded while the PC streams.
    private let encodeLock = NSLock()
    private var encodeEnabled = false
    private var encoding: Bool {
        get { encodeLock.lock(); defer { encodeLock.unlock() }; return encodeEnabled }
        set { encodeLock.lock(); encodeEnabled = newValue; encodeLock.unlock() }
    }

    init() {
        camera.onFrame = { [weak self] buffer in
            guard let self else { return }
            self.preview.display(buffer)
            guard self.encoding else { return }
            self.encoder.encode(buffer)
        }
        encoder.onOutput = { [weak self] out in self?.queue.async { self?.send(frame: out) } }
        encoder.onError = { [weak self] status in
            self?.queue.async { self?.reportError(.encoderFailure, "encoder error \(status)") }
        }
        preview.onPiPChange = { [weak self] active in
            self?.queue.async { self?.pipChanged(active) }
        }
    }

    func start() {
        queue.async { [self] in
            server.onConnect = { [weak self] in self?.connected() }
            server.onDisconnect = { [weak self] in self?.disconnected() }
            server.onData = { [weak self] data in self?.received(data) }
            server.onListenerState = { [weak self] text in self?.update { $0.message = text == "Listening" ? "Waiting for PC" : text } }
            server.onWifiState = { [weak self] text in self?.update { $0.wifiState = text } }
            server.keyLookup = { [pairings] id in pairings.key(for: id) }
            server.deviceIdHex = pairings.deviceIdHex
            camera.setOptions(mirror: mirror, rotation: rotation)
            server.start()
            server.setWifi(enabled: wireless)
            startTimers()
            keepAlive.start()  // silent audio: keeps the app running after the user leaves it
            startPreview()
        }
        let center = NotificationCenter.default
        center.addObserver(forName: UIApplication.willResignActiveNotification, object: nil, queue: nil) { [weak self] _ in
            self?.queue.async { self?.leavingForeground() }
        }
        center.addObserver(forName: UIApplication.didEnterBackgroundNotification, object: nil, queue: nil) { [weak self] _ in
            self?.queue.async { self?.enteredBackground() }
        }
        center.addObserver(forName: UIApplication.willEnterForegroundNotification, object: nil, queue: nil) { [weak self] _ in
            self?.queue.async { self?.returnedToForeground() }
        }
        center.addObserver(forName: UIApplication.didBecomeActiveNotification, object: nil, queue: nil) { [weak self] _ in
            self?.queue.async { self?.becameActive() }
        }
        center.addObserver(forName: .AVCaptureSessionWasInterrupted, object: camera.session, queue: nil) { [weak self] note in
            let reason = (note.userInfo?[AVCaptureSessionInterruptionReasonKey] as? Int)
                .flatMap(AVCaptureSession.InterruptionReason.init(rawValue:))
            self?.queue.async { self?.interrupted(reason) }
        }
        center.addObserver(forName: .AVCaptureSessionInterruptionEnded, object: camera.session, queue: nil) { [weak self] _ in
            self?.queue.async { self?.interruptionEnded() }
        }
        center.addObserver(forName: ProcessInfo.thermalStateDidChangeNotification, object: nil, queue: nil) { [weak self] _ in
            self?.queue.async { self?.thermalChanged() }
        }
        UIDevice.current.isBatteryMonitoringEnabled = true
    }

    /// Lens in use when the app starts (remembered from last time).
    var initialCamera: UInt8 { queue.sync { cameraId } }
    var initialQuality: CaptureQuality { queue.sync { quality } }
    var initialMirror: Bool { queue.sync { mirror } }
    /// "Hide preview" is phone-only; kept across launches.
    var initialDimmed: Bool { UserDefaults.standard.bool(forKey: Self.dimKey) }
    func rememberDimmed(_ on: Bool) { UserDefaults.standard.set(on, forKey: Self.dimKey) }
    var initialWireless: Bool { queue.sync { wireless } }

    /// Wireless toggled on the phone. Turning it on during a USB session accepts that PC's pending offer.
    func setWireless(_ on: Bool) {
        queue.async { [self] in
            wireless = on
            UserDefaults.standard.set(on, forKey: Self.wirelessKey)
            server.setWifi(enabled: on)
            if on, let offer = pendingOffer, server.isConnected, !server.isWifi {
                pendingOffer = nil
                acceptPairing(offer.hostId, offer.key, offer.name)
            }
        }
    }

    /// Forgets a paired PC; an open Wi-Fi session with it ends.
    func forgetHost(_ hostId: Data) {
        queue.async { [self] in
            pairings.forget(hostId: hostId)
            if server.isWifi, server.wifiHostId == hostId { server.disconnect() }
            publishPairings()
        }
    }

    private func acceptPairing(_ hostId: Data, _ key: Data, _ name: String) {
        pairings.store(hostId: hostId, key: key, name: name)
        send(.wifiPaired(status: 0, deviceId: pairings.deviceId, name: UIDevice.current.name, port: Wire.wifiPort,
                         address: WifiPairings.wifiAddress()))
        publishPairings()
    }

    private func publishPairings() {
        let hosts = pairings.all
        DispatchQueue.main.async { [weak self] in self?.onPairingsChange?(hosts) }
    }

    func selectQuality(_ value: CaptureQuality) {
        queue.async { [self] in
            rememberQuality(value)
            if server.isConnected { send(.setQuality(value)) }
        }
    }

    private func rememberQuality(_ value: CaptureQuality) {
        quality = value
        UserDefaults.standard.set(Int(value.rawValue), forKey: Self.qualityKey)
        DispatchQueue.main.async { [weak self] in self?.onQualityChange?(value) }
    }

    /// Mirror toggled on the phone.
    func setMirror(_ on: Bool) {
        queue.async { [self] in
            mirror = on
            camera.setOptions(mirror: mirror, rotation: rotation)
            // The PC keeps the same choice (it ignores rotation and dimming from the phone).
            if server.isConnected { send(.setOptions(mirror: on, rotation: rotation, dimPreview: false)) }
        }
    }

    /// Lens picked on the phone.
    func selectCamera(_ id: UInt8) {
        queue.async { [self] in
            cameraId = id
            if streaming { applyCapture() } else { startPreview() }
        }
    }

    /// Runs the camera for the on-screen preview while the PC isn't streaming (no encoding).
    private func startPreview() {
        guard !paused, !streaming else { return }
        encoding = false
        let formats = camera.cameras.first(where: { $0.id == cameraId })?.formats ?? camera.cameras.first?.formats ?? []
        guard let f = formats.first(where: { $0.width <= 1920 && $0.height <= 1080 }) ?? formats.last else { return }
        camera.start(cameraId: cameraId, width: f.width, height: f.height, fps: min(30, f.maxFps),
                     cinematic: cinematicWanted, aperture: cinematicAperture) { [weak self] _ in
            guard let self else { return }
            self.queue.async { self.reportCinematic() }
        }
    }

    /// Sends the Cinematic Video state of the selected lens to the host (call on `queue`).
    private func reportCinematic() {
        guard server.isConnected else { return }
        func x100(_ f: Float) -> UInt16 { f > 0 ? UInt16(clamping: Int((f * 100).rounded())) : 0 }
        send(.cinematic(supported: camera.cinematicSupported, enabled: camera.cinematicActive,
                        minApertureX100: x100(camera.cinematicMinAperture),
                        maxApertureX100: x100(camera.cinematicMaxAperture),
                        defaultApertureX100: x100(camera.cinematicDefaultAperture),
                        currentApertureX100: x100(camera.cinematicAperture)))
    }

    // MARK: Connection

    private func connected() {
        parser = StreamParser()
        configSent = false
        let device = UIDevice.current
        send(.hello(minVersion: Wire.version, maxVersion: Wire.version, role: .device,
                    appVersion: Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String ?? "0",
                    name: device.name, model: Self.modelIdentifier()))
        // Announce the saved preference before Caps so the host's first Start uses it.
        send(.setQuality(quality))
        if let m = savedMirror { send(.setOptions(mirror: m, rotation: rotation, dimPreview: false)) }
        send(.caps(cameras: camera.cameras, codecs: 1))
        reportCinematic()
        let transport = server.isWifi ? "Wi-Fi" : "USB"
        update { $0.connected = true; $0.message = "Connected"; $0.transport = transport }
    }

    private func disconnected() {
        pendingOffer = nil
        stopStreaming()
        update { $0.connected = false; $0.streaming = false; $0.message = "Waiting for PC"; $0.transport = "" }
    }

    private func received(_ data: Data) {
        parser.feed(data)
        while true {
            switch parser.next() {
            case .needMore: return
            case .fatal:
                server.disconnect()
                return
            case .message(let m): handle(m)
            }
        }
    }

    private func handle(_ m: Message) {
        switch m {
        case let .hello(minV, maxV, _, _, _, _):
            if minV > Wire.version || maxV < Wire.version {
                send(.error(code: ErrorCode.unsupportedVersion.rawValue, message: "protocol version mismatch"))
                server.disconnect()
            }
        case let .setCamera(id):
            cameraId = id
            DispatchQueue.main.async { [weak self] in self?.onRemoteChange?(id, false) }
            if streaming { applyCapture() } else { startPreview() }
        case let .setQuality(value):
            // The host follows with SetFormat: it owns capability negotiation and output scaling.
            rememberQuality(value)
        case let .wifiPair(hostId, key, name):
            // Keys are only accepted over the trusted USB link, never over the network.
            guard !server.isWifi, hostId.count == 16, key.count == Noise.keySize else { break }
            if wireless {
                acceptPairing(hostId, key, name)
            } else {
                pendingOffer = (hostId, key, name)
                send(.wifiPaired(status: 1, deviceId: pairings.deviceId, name: UIDevice.current.name, port: Wire.wifiPort,
                                 address: ""))
            }
        case let .setCinematic(enabled, apertureX100):
            // Restart capture so the phone applies the new Cinematic setup; the result is reported
            // back in a Cinematic message (the lens may not support it, or the format may differ).
            cinematicWanted = enabled
            if apertureX100 > 0 { cinematicAperture = Float(apertureX100) / 100 }
            if streaming { applyCapture() } else { startPreview() }
        case let .setFormat(w, h, fps, _, bitrate):
            format = (w, h, max(1, fps))
            requestedBitrate = bitrate
            if streaming { applyCapture() }
        case .start:
            streaming = true
            applyCapture()
        case .stop:
            stopStreaming()
        case .requestKeyframe:
            encoder.requestKeyframe()
            dropUntilKeyframe = true
        case let .setOptions(mirror, rotation, dim):
            self.mirror = mirror
            self.rotation = rotation
            camera.setOptions(mirror: mirror, rotation: rotation)
            DispatchQueue.main.async { [weak self] in self?.onRemoteMirror?(mirror) }
            configSent = false  // size may change with rotation; the encoder will emit a new config
            DispatchQueue.main.async { [weak self] in
                guard let self else { return }
                self.onRemoteChange?(self.cameraId, dim)
            }
        default:
            break
        }
    }

    // MARK: Streaming

    private func effectiveFormat() -> (fps: Int, bitrateKbps: Int) {
        var fps = Int(format.fps)
        var bitrate = requestedBitrate > 0 ? Int(requestedBitrate) : Self.defaultBitrate(Int(format.width), Int(format.height), fps)
        if thermalLimited {
            fps = min(fps, 30)
            bitrate /= 2
        }
        return (fps, bitrate)
    }

    private func applyCapture() {
        guard !paused else { return }
        captureGeneration += 1
        let generation = captureGeneration
        encoding = false
        let f = effectiveFormat()
        encoder.configure(fps: f.fps, bitrateKbps: f.bitrateKbps)
        configSent = false
        camera.start(cameraId: cameraId, width: format.width, height: format.height, fps: UInt16(f.fps),
                     cinematic: cinematicWanted, aperture: cinematicAperture) { [weak self] ok in
            guard let self else { return }
            self.queue.async {
                guard generation == self.captureGeneration, self.streaming, !self.paused else { return }
                if ok {
                    self.encoding = self.streaming
                    self.update { $0.streaming = true; $0.width = Int(self.format.width); $0.height = Int(self.format.height); $0.message = "Streaming" }
                    self.reportCinematic()
                } else {
                    self.reportError(.invalidFormat, "cannot capture \(self.format.width)x\(self.format.height) @ \(self.format.fps)")
                }
            }
        }
    }

    private func stopStreaming() {
        captureGeneration += 1
        streaming = false
        encoding = false
        encoder.invalidate()
        startPreview()
        configSent = false
        update { $0.streaming = false; $0.fps = 0; $0.mbps = 0; $0.message = $0.connected ? "Connected" : "Waiting for PC" }
    }

    /// The app is about to leave the foreground. Start the hidden PiP while iOS still allows it,
    /// so the camera stays available in the background.
    private func leavingForeground() {
        guard streaming, camera.backgroundCaptureEnabled else { return }
        DispatchQueue.main.async { [weak self] in self?.preview.startPiP() }
    }

    /// The user left the app. Without multitasking camera access the camera must pause. With it,
    /// capture continues only while the hidden PiP is active; pause if the system interrupts us
    /// and PiP does not start.
    private func enteredBackground() {
        inBackground = true
        guard camera.backgroundCaptureEnabled else {
            setPaused(true)
            return
        }
        guard streaming else { return }
        DispatchQueue.main.async { [weak self] in self?.preview.startPiP() }
        scheduleBackgroundPause(after: 2.0)
    }

    private func returnedToForeground() {
        inBackground = false
        cancelBackgroundPause()
        server.relisten()  // the listening socket may not have survived suspension
        DispatchQueue.main.async { [weak self] in self?.preview.stopPiP() }
        if paused {
            setPaused(false)
        } else {
            camera.resume()
        }
    }

    /// The app is active again without having gone to the background (e.g. Control Center was
    /// opened): remove the hidden PiP that leavingForeground started.
    private func becameActive() {
        guard !inBackground else { return }
        DispatchQueue.main.async { [weak self] in self?.preview.stopPiP() }
    }

    private func interrupted(_ reason: AVCaptureSession.InterruptionReason?) {
        if let reason { NSLog("[tethercam] capture interrupted (reason \(reason.rawValue))") }
        captureInterrupted = true
        // Going to the background is allowed while PiP starts; wait for it before pausing.
        if reason == .videoDeviceNotAvailableInBackground, camera.backgroundCaptureEnabled, streaming {
            scheduleBackgroundPause(after: 1.5)
        } else {
            setPaused(true)
        }
    }

    private func interruptionEnded() {
        captureInterrupted = false
        cancelBackgroundPause()
        setPaused(false)
    }

    private func pipChanged(_ active: Bool) {
        pipActive = active
        if active {
            cancelBackgroundPause()
            if paused {
                setPaused(false)
            } else {
                camera.resume()
            }
        } else if inBackground {
            if camera.backgroundCaptureEnabled {
                scheduleBackgroundPause(after: 0.5)
            } else {
                setPaused(true)
            }
        }
    }

    /// Pauses after `delay` only if we are still backgrounded, interrupted, and without PiP.
    private func scheduleBackgroundPause(after delay: TimeInterval) {
        pauseGeneration += 1
        let generation = pauseGeneration
        queue.asyncAfter(deadline: .now() + delay) { [weak self] in
            guard let self, self.pauseGeneration == generation else { return }
            guard self.inBackground, self.streaming, self.captureInterrupted, !self.pipActive else { return }
            self.setPaused(true)
        }
    }

    private func cancelBackgroundPause() {
        pauseGeneration += 1
    }

    private func setPaused(_ p: Bool) {
        guard paused != p else { return }
        paused = p
        if p {
            send(.error(code: ErrorCode.cameraUnavailable.rawValue, message: "Tethercam is paused (app backgrounded or iPhone locked)"))
            update { $0.message = "Paused" }
        } else {
            captureInterrupted = false
            if streaming {
                camera.resume()
                applyCapture()
            } else {
                camera.resume()
                startPreview()
            }
        }
    }

    private func thermalChanged() {
        let state = ProcessInfo.processInfo.thermalState
        let limited = state == .serious || state == .critical
        if state == .critical, streaming {
            send(.error(code: ErrorCode.thermalShutdown.rawValue, message: "iPhone is too hot; camera stopped"))
            stopStreaming()
            update { $0.message = "Too hot: let the iPhone cool down" }
            return
        }
        if limited != thermalLimited {
            thermalLimited = limited
            if streaming { applyCapture() }
        }
    }

    private func send(frame out: H264Encoder.Output) {
        guard streaming, !paused, server.isConnected else { return }
        // Backpressure: if more than ~250 ms of video is queued, drop until the next keyframe.
        let f = effectiveFormat()
        let budget = Int(Double(f.bitrateKbps) * 1000 / 8 * Self.backpressureSeconds)
        if server.bytesInFlight > max(budget, 512 * 1024) {
            if !dropUntilKeyframe { encoder.requestKeyframe() }
            dropUntilKeyframe = true
            return
        }
        if dropUntilKeyframe && !out.keyframe { return }
        dropUntilKeyframe = false

        if out.keyframe, let ps = out.parameterSets, !ps.isEmpty, !configSent || ps != lastParameterSets {
            send(.videoConfig(codec: 0, width: UInt16(encoder.width), height: UInt16(encoder.height),
                              fps: UInt16(f.fps), parameterSets: ps))
            lastParameterSets = ps
            configSent = true
        }
        guard configSent else { return }
        send(.videoFrame(ptsUs: out.ptsUs, keyframe: out.keyframe, data: out.annexB))
        windowBytes += out.annexB.count
        windowFrames += 1
    }

    private func send(_ m: Message) { server.send(m.encoded()) }

    private func reportError(_ code: ErrorCode, _ text: String) {
        send(.error(code: code.rawValue, message: text))
        update { $0.message = text }
    }

    // MARK: Timers and stats

    private func startTimers() {
        let t = DispatchSource.makeTimerSource(queue: queue)
        t.schedule(deadline: .now() + 1, repeating: 1)
        var tick = 0
        t.setEventHandler { [weak self] in
            guard let self else { return }
            tick += 1
            guard self.server.isConnected else { return }
            self.send(.heartbeat(sendTimeUs: UInt64(Date().timeIntervalSince1970 * 1_000_000)))
            let now = Date()
            let dt = now.timeIntervalSince(self.windowStart)
            if tick % 2 == 0, dt > 0 {
                let fps = Double(self.windowFrames) / dt
                let kbps = Double(self.windowBytes) * 8 / dt / 1000
                let battery = UIDevice.current.batteryLevel
                let charging = UIDevice.current.batteryState == .charging || UIDevice.current.batteryState == .full
                if self.streaming {
                    self.send(.status(thermal: Self.thermalByte(), battery: battery < 0 ? 255 : UInt8(battery * 100),
                                      charging: charging, bitrateKbps: UInt32(kbps), fpsX100: UInt16(min(65535, fps * 100)),
                                      cameraId: self.cameraId))
                }
                self.update { $0.fps = fps; $0.mbps = kbps / 1000 }
                self.windowStart = now
                self.windowBytes = 0
                self.windowFrames = 0
            }
        }
        t.resume()
        heartbeatTimer = t
    }

    private func update(_ change: (inout Stats) -> Void) {
        change(&stats)
        let snapshot = stats
        DispatchQueue.main.async { [weak self] in self?.onStats?(snapshot) }
    }

    static func defaultBitrate(_ w: Int, _ h: Int, _ fps: Int) -> Int {
        // Same table as windows/common/src/formats.cpp: 1080p30 = 12 Mbps, 4K30 = 40 Mbps, 60 fps ~1.7x.
        let base = 12000.0 * pow(Double(w * h) / (1920.0 * 1080.0), 0.87)
        return Int(min(150_000, max(2000, base * (fps > 30 ? 1.7 : 1.0))))
    }

    static func thermalByte() -> UInt8 {
        switch ProcessInfo.processInfo.thermalState {
        case .nominal: return 0
        case .fair: return 1
        case .serious: return 2
        case .critical: return 3
        @unknown default: return 0
        }
    }

    static func modelIdentifier() -> String {
        var info = utsname()
        uname(&info)
        return withUnsafeBytes(of: &info.machine) { raw in
            String(decoding: raw.prefix(while: { $0 != 0 }), as: UTF8.self)
        }
    }
}
