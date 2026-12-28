import AVFoundation
import Foundation
import UIKit

/// Owns the AVCaptureSession: lens discovery, capabilities, format selection, and frame delivery
/// (TECH_SPEC §5). All configuration happens on `sessionQueue`; frames arrive on `videoQueue`.
final class CameraController: NSObject, AVCaptureVideoDataOutputSampleBufferDelegate, @unchecked Sendable {
    let session = AVCaptureSession()
    private let sessionQueue = DispatchQueue(label: "tethercam.camera")
    private let videoQueue = DispatchQueue(label: "tethercam.video", qos: .userInteractive)
    private let output = AVCaptureVideoDataOutput()
    private var input: AVCaptureDeviceInput?
    private var devices: [UInt8: AVCaptureDevice] = [:]
    /// Camera-app zoom factor for the extra back zoom choices (1.5×, 2×); absent means 1×.
    private var zoomFactors: [UInt8: CGFloat] = [:]
    /// Cinematic-capable camera for each lens id (the physical lens itself, or the back virtual
    /// camera / front TrueDepth camera when only those report Cinematic formats; iOS 26+).
    private var cinematicDevices: [UInt8: AVCaptureDevice] = [:]
    private(set) var cameras: [CameraInfo] = []
    // Cinematic Video state for the selected lens, written by configure() on sessionQueue.
    private(set) var cinematicSupported = false
    private(set) var cinematicActive = false
    private(set) var cinematicAperture: Float = 0   // f-number in effect, 0 when inactive
    private(set) var cinematicMinAperture: Float = 0
    private(set) var cinematicMaxAperture: Float = 0
    private(set) var cinematicDefaultAperture: Float = 0
    private var mirror = false
    /// Extra rotation requested by the PC (tray menu), added to the automatic angle.
    private var rotation: UInt16 = 0
    /// Angle that keeps the picture level for the way the phone is held (0 = landscape, home side right).
    private var autoAngle: CGFloat = 0
    private var rotationCoordinator: AnyObject?
    private var rotationObservation: NSKeyValueObservation?
    private var orientationObserver: NSObjectProtocol?

    /// True when the system lets this app keep the camera while it is in the background
    /// (iOS 18+ linked against the iOS 18 SDK with the VoIP background mode, while the hidden
    /// background PiP is active).
    private(set) var backgroundCaptureEnabled = false

    /// Called on `videoQueue` for every captured frame.
    var onFrame: ((CMSampleBuffer) -> Void)?

    static let maxWidth: UInt16 = 3840
    static let maxHeight: UInt16 = 2160

    override init() {
        super.init()
        // iOS 18+: with UIBackgroundModes = voip the capture session can keep running in the
        // background while a PiP window is active (the app uses a hidden 0.1 pt PiP).
        if session.isMultitaskingCameraAccessSupported {
            session.isMultitaskingCameraAccessEnabled = true
        }
        backgroundCaptureEnabled = session.isMultitaskingCameraAccessEnabled
        discover()
        if #unavailable(iOS 17.0) { observeDeviceOrientation() }
    }

    deinit {
        if let o = orientationObserver { NotificationCenter.default.removeObserver(o) }
    }

    // MARK: Orientation

    /// iOS 17+: follow the horizon-level angle for the active camera.
    private func trackRotation(of device: AVCaptureDevice) {
        guard #available(iOS 17.0, *) else { return }
        let coordinator = AVCaptureDevice.RotationCoordinator(device: device, previewLayer: nil)
        rotationCoordinator = coordinator
        rotationObservation = coordinator.observe(\.videoRotationAngleForHorizonLevelCapture, options: [.initial, .new]) {
            [weak self] c, _ in
            let angle = c.videoRotationAngleForHorizonLevelCapture
            self?.sessionQueue.async {
                guard let self else { return }
                self.autoAngle = angle
                self.applyConnectionOptions()
            }
        }
    }

    /// iOS 16: map device orientation changes to a capture angle.
    private func observeDeviceOrientation() {
        DispatchQueue.main.async { [weak self] in
            UIDevice.current.beginGeneratingDeviceOrientationNotifications()
            self?.orientationObserver = NotificationCenter.default.addObserver(
                forName: UIDevice.orientationDidChangeNotification, object: nil, queue: .main
            ) { [weak self] _ in
                let angle: CGFloat
                switch UIDevice.current.orientation {
                case .landscapeLeft: angle = 0
                case .portrait: angle = 90
                case .landscapeRight: angle = 180
                case .portraitUpsideDown: angle = 270
                default: return  // face up/down or unknown: keep the last angle
                }
                self?.sessionQueue.async {
                    guard let self else { return }
                    self.autoAngle = angle
                    self.applyConnectionOptions()
                }
            }
        }
    }

    // MARK: Discovery

    private func discover() {
        let types: [AVCaptureDevice.DeviceType] = [.builtInWideAngleCamera, .builtInUltraWideCamera, .builtInTelephotoCamera]
        let found = AVCaptureDevice.DiscoverySession(deviceTypes: types, mediaType: .video, position: .unspecified).devices
        var id: UInt8 = 0
        // Back cameras first (wide, ultra wide, tele), then front.
        let order: [(AVCaptureDevice.Position, AVCaptureDevice.DeviceType, Lens, String)] = [
            (.back, .builtInWideAngleCamera, .wide, "Back Wide"),
            (.back, .builtInUltraWideCamera, .ultraWide, "Back Ultra Wide"),
            (.back, .builtInTelephotoCamera, .telephoto, "Back Telephoto"),
            (.front, .builtInWideAngleCamera, .front, "Front"),
        ]
        let zoom = Self.backZoomFactors()
        for (position, type, lens, label) in order {
            guard let device = found.first(where: { $0.position == position && $0.deviceType == type }) else { continue }
            let formats = Self.videoFormats(of: device)
            guard !formats.isEmpty else { continue }
            devices[id] = device
            if let cinema = Self.cinematicDevice(for: device, position: position, lens: lens) {
                cinematicDevices[id] = cinema
            }
            // Back lenses carry their Camera-app zoom factor ("Back Telephoto 5×"); the PC shows it too.
            var name = label
            if position == .back, let factor = zoom[lens] { name += " " + Self.zoomText(factor) }
            cameras.append(CameraInfo(id: id, position: position == .front ? .front : .back, lens: lens,
                                      label: name, formats: formats))
            id += 1
        }
        // Extra zoom choices on the back wide camera, like the Camera app's 1.5× and 2×: digital
        // zoom on the wide lens. Offered when there is no telephoto lens to provide them.
        let hasTelephoto = cameras.contains { $0.position == .back && $0.lens == .telephoto }
        if !hasTelephoto, let wide = cameras.first(where: { $0.position == .back && $0.lens == .wide }),
           let wideDevice = devices[wide.id] {
            for factor in [CGFloat(1.5), 2] {
                devices[id] = wideDevice
                zoomFactors[id] = factor
                if let cinema = Self.cinematicDevice(for: wideDevice, position: .back, lens: .wide) {
                    cinematicDevices[id] = cinema
                }
                cameras.append(CameraInfo(id: id, position: .back, lens: .wide,
                                          label: "Back Wide " + Self.zoomText(Double(factor)), formats: wide.formats))
                id += 1
            }
        }
    }

    /// Zoom factors as the Camera app shows them (wide = 1×), from the multi-camera switch-over points.
    static func backZoomFactors() -> [Lens: Double] {
        var factors: [Lens: Double] = [.wide: 1]
        let session = AVCaptureDevice.DiscoverySession(
            deviceTypes: [.builtInTripleCamera, .builtInDualWideCamera, .builtInDualCamera], mediaType: .video, position: .back)
        guard let virtual = session.devices.first else { return factors }
        let points = virtual.virtualDeviceSwitchOverVideoZoomFactors.map { $0.doubleValue }
        switch virtual.deviceType {
        case .builtInTripleCamera where points.count >= 2:  // ultra wide, wide, tele
            factors[.ultraWide] = 1 / points[0]
            factors[.telephoto] = points[1] / points[0]
        case .builtInDualWideCamera where points.count >= 1:  // ultra wide, wide
            factors[.ultraWide] = 1 / points[0]
        case .builtInDualCamera where points.count >= 1:  // wide, tele
            factors[.telephoto] = points[0]
        default:
            break
        }
        return factors
    }

    static func zoomText(_ factor: Double) -> String {
        let rounded = (factor * 10).rounded() / 10
        let text = rounded == rounded.rounded() ? String(Int(rounded)) : String(format: "%.1f", rounded)
        return text + "\u{00D7}"
    }

    /// Zoom base for a virtual back camera: its videoZoomFactor is relative to the widest lens,
    /// so a camera-app factor of 1× equals the first switch-over point (2.0 on Dual Wide/Triple).
    static func widestZoomBase(of device: AVCaptureDevice) -> CGFloat {
        guard let widest = device.constituentDevices.first,
              widest.deviceType == .builtInUltraWideCamera,
              let handoff = device.virtualDeviceSwitchOverVideoZoomFactors.first else { return 1 }
        return CGFloat(truncating: handoff)
    }

    /// The camera that captures Cinematic Video for a lens: the lens itself if one of its formats
    /// supports it, otherwise (as Apple documents) the back virtual camera (Triple/Dual Wide) for
    /// the wide lens and the TrueDepth camera for the front. Nil when Cinematic is not available.
    static func cinematicDevice(for device: AVCaptureDevice, position: AVCaptureDevice.Position, lens: Lens) -> AVCaptureDevice? {
        guard #available(iOS 26.0, *) else { return nil }
        if device.formats.contains(where: { $0.isCinematicVideoCaptureSupported }) { return device }
        var types: [AVCaptureDevice.DeviceType] = []
        if position == .back, lens == .wide {
            types = [.builtInTripleCamera, .builtInDualWideCamera, .builtInDualCamera]
        } else if position == .front {
            types = [.builtInTrueDepthCamera]
        } else {
            return nil
        }
        let found = AVCaptureDevice.DiscoverySession(deviceTypes: types, mediaType: .video, position: position).devices
        for type in types {
            if let d = found.first(where: { $0.deviceType == type && $0.formats.contains { $0.isCinematicVideoCaptureSupported } }) {
                return d
            }
        }
        return nil
    }

    /// Cinematic-capable format closest to the requested size (exact size first), always 30 fps.
    @available(iOS 26.0, *)
    static func bestCinematicFormat(device: AVCaptureDevice, width: UInt16, height: UInt16) -> AVCaptureDevice.Format? {
        let candidates = device.formats.filter { format in
            guard format.isCinematicVideoCaptureSupported else { return false }
            let subtype = CMFormatDescriptionGetMediaSubType(format.formatDescription)
            guard subtype == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
                || subtype == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange else { return false }
            return format.videoSupportedFrameRateRanges.contains { $0.minFrameRate <= 30 && 30 <= $0.maxFrameRate }
        }
        guard !candidates.isEmpty else { return nil }
        let wantWidth = Int32(width), wantHeight = Int32(height)
        if let exact = candidates.first(where: {
            let d = CMVideoFormatDescriptionGetDimensions($0.formatDescription)
            return d.width == wantWidth && d.height == wantHeight
        }) { return exact }
        // No exact size: 4K for requests above 1080p, else 1080p (the two Cinematic sizes Apple documents).
        let wants4K = Int(width) * Int(height) > 1920 * 1080
        let target = wants4K ? 3840 : 1920
        return candidates.min { a, b in
            let da = CMVideoFormatDescriptionGetDimensions(a.formatDescription)
            let db = CMVideoFormatDescriptionGetDimensions(b.formatDescription)
            return abs(Int(da.width) - target) < abs(Int(db.width) - target)
        }
    }

    /// Unique 8-bit 4:2:0 video sizes with their highest frame rate (capped at 60), largest first.
    static func videoFormats(of device: AVCaptureDevice) -> [VideoFormat] {
        var best: [String: VideoFormat] = [:]
        for format in device.formats {
            let subtype = CMFormatDescriptionGetMediaSubType(format.formatDescription)
            guard subtype == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
                || subtype == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange else { continue }
            let dims = CMVideoFormatDescriptionGetDimensions(format.formatDescription)
            guard dims.width > 0, dims.height > 0, dims.width <= Int32(maxWidth), dims.height <= Int32(maxHeight) else { continue }
            let maxRate = format.videoSupportedFrameRateRanges.map(\.maxFrameRate).max() ?? 0
            let fps = UInt16(min(60, maxRate.rounded(.down)))
            guard fps >= 15 else { continue }
            let key = "\(dims.width)x\(dims.height)"
            let candidate = VideoFormat(width: UInt16(dims.width), height: UInt16(dims.height), maxFps: fps)
            if let existing = best[key], existing.maxFps >= fps { continue }
            best[key] = candidate
        }
        return best.values.sorted { Int($0.width) * Int($0.height) > Int($1.width) * Int($1.height) }
    }

    // MARK: Configuration

    /// Selects lens and format and starts capturing. Completion runs on the session queue.
    /// `cinematic` turns on Cinematic Video (depth of field, automatic subject tracking) when the
    /// lens supports it; `aperture` is the simulated f-number (0 = format default).
    func start(cameraId: UInt8, width: UInt16, height: UInt16, fps: UInt16, cinematic: Bool = false, aperture: Float = 0,
               completion: @escaping (Bool) -> Void) {
        sessionQueue.async { [self] in
            completion(configure(cameraId: cameraId, width: width, height: height, fps: fps, cinematic: cinematic,
                                 aperture: aperture))
        }
    }

    func stop() {
        sessionQueue.async { [self] in
            if session.isRunning { session.stopRunning() }
        }
    }

    /// Restarts capture after an interruption (e.g. the app returned to the foreground).
    func resume() {
        sessionQueue.async { [self] in
            if input != nil, !session.isRunning { session.startRunning() }
        }
    }

    func setOptions(mirror: Bool, rotation: UInt16) {
        sessionQueue.async { [self] in
            self.mirror = mirror
            self.rotation = rotation
            applyConnectionOptions()
        }
    }

    private func configure(cameraId: UInt8, width: UInt16, height: UInt16, fps: UInt16, cinematic: Bool, aperture: Float) -> Bool {
        let physical = devices[cameraId] ?? devices.values.first
        guard let physical else { return false }
        let zoom = zoomFactors[cameraId] ?? 1
        var device = physical
        var format: AVCaptureDevice.Format?
        var wantCinematic = false
        var range: (min: Float, max: Float, def: Float)?
        if #available(iOS 26.0, *), let cinema = cinematicDevices[cameraId],
           let f = Self.bestCinematicFormat(device: cinema, width: width, height: height) {
            // The aperture range comes from the Cinematic format and is reported even while
            // Cinematic is off, so the PC can show its toggle and offer the right range.
            let lo = f.minSimulatedAperture, hi = f.maxSimulatedAperture
            if lo > 0, hi > lo {
                range = (lo, hi, f.defaultSimulatedAperture > 0 ? f.defaultSimulatedAperture : lo)
                if cinematic {
                    device = cinema
                    format = f
                    wantCinematic = true
                }
            }
        }
        if format == nil {
            device = physical
            format = Self.bestFormat(device: physical, width: width, height: height, fps: fps)
        }
        guard let format else { return false }
        // Cinematic Video needs a fresh pipeline, so stop capture before reconfiguring.
        if session.isRunning, cinematicActive || wantCinematic { session.stopRunning() }

        session.beginConfiguration()
        session.sessionPreset = .inputPriority
        if input?.device != device {
            if let old = input { session.removeInput(old) }
            guard let newInput = try? AVCaptureDeviceInput(device: device), session.canAddInput(newInput) else {
                session.commitConfiguration()
                return false
            }
            session.addInput(newInput)
            input = newInput
            trackRotation(of: device)
        }
        if !session.outputs.contains(output) {
            output.videoSettings = [kCVPixelBufferPixelFormatTypeKey as String: kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange]
            output.alwaysDiscardsLateVideoFrames = true
            output.setSampleBufferDelegate(self, queue: videoQueue)
            guard session.canAddOutput(output) else {
                session.commitConfiguration()
                return false
            }
            session.addOutput(output)
        }
        do {
            try device.lockForConfiguration()
            device.activeFormat = format
            let rate = wantCinematic ? min(fps, 30) : fps
            let duration = CMTime(value: 1, timescale: CMTimeScale(rate))
            device.activeVideoMinFrameDuration = duration
            device.activeVideoMaxFrameDuration = duration
            // Cinematic Video forces continuous auto focus; changing focus mode while it is on throws.
            if !wantCinematic, device.isFocusModeSupported(.continuousAutoFocus) {
                device.focusMode = .continuousAutoFocus
            }
            if device.isExposureModeSupported(.continuousAutoExposure) { device.exposureMode = .continuousAutoExposure }
            // Digital zoom of the 1.5× / 2× back lens choices (and reset to 1× on the plain wide lens).
            if !wantCinematic {
                device.videoZoomFactor = min(max(zoom, 1), device.activeFormat.videoMaxZoomFactor)
            }
            device.unlockForConfiguration()
        } catch {
            session.commitConfiguration()
            return false
        }
        session.commitConfiguration()

        // Cinematic Video is enabled on the input once the session holds the Cinematic format.
        var active = false
        var applied: Float = 0
        if #available(iOS 26.0, *), let input {
            if wantCinematic, let range, input.isCinematicVideoCaptureSupported {
                if !input.isCinematicVideoCaptureEnabled {
                    session.beginConfiguration()
                    input.isCinematicVideoCaptureEnabled = true
                    session.commitConfiguration()
                }
                active = true
                // simulatedAperture must be set before capture starts and inside the format's range.
                applied = min(max(aperture > 0 ? aperture : range.def, range.min), range.max)
                input.simulatedAperture = applied
                // The virtual camera's zoom factor is relative to its widest lens (the ultra-wide),
                // so convert the camera-app factor and stay inside the Cinematic zoom range.
                let lo = max(CGFloat(1), format.videoMinZoomFactorForCinematicVideo)
                let hi = format.videoMaxZoomFactorForCinematicVideo
                var target = zoom * Self.widestZoomBase(of: device)
                if hi >= lo { target = min(max(target, lo), hi) }
                do {
                    try device.lockForConfiguration()
                    device.videoZoomFactor = target
                    device.unlockForConfiguration()
                } catch {}
            } else if input.isCinematicVideoCaptureEnabled {
                session.beginConfiguration()
                input.isCinematicVideoCaptureEnabled = false
                session.commitConfiguration()
            }
        }
        cinematicSupported = cinematicDevices[cameraId] != nil && range != nil
        cinematicActive = active
        cinematicAperture = active ? applied : 0
        cinematicMinAperture = range?.min ?? 0
        cinematicMaxAperture = range?.max ?? 0
        cinematicDefaultAperture = range?.def ?? 0
        applyConnectionOptions()
        if !session.isRunning {
            // startRunning must not be called inside begin/commitConfiguration.
            sessionQueue.async { [self] in session.startRunning() }
        }
        return true
    }

    private func applyConnectionOptions() {
        guard let connection = output.connection(with: .video) else { return }
        if connection.isVideoStabilizationSupported { connection.preferredVideoStabilizationMode = .off }
        if connection.isVideoMirroringSupported {
            connection.automaticallyAdjustsVideoMirroring = false
            connection.isVideoMirrored = mirror
        }
        let total = (Int(autoAngle.rounded()) + Int(rotation)) % 360
        if #available(iOS 17.0, *) {
            let angle = CGFloat(total)
            if connection.isVideoRotationAngleSupported(angle) { connection.videoRotationAngle = angle }
        } else if connection.isVideoOrientationSupported {
            switch total {
            case 90: connection.videoOrientation = .portrait
            case 180: connection.videoOrientation = .landscapeLeft
            case 270: connection.videoOrientation = .portraitUpsideDown
            default: connection.videoOrientation = .landscapeRight
            }
        }
    }

    static func bestFormat(device: AVCaptureDevice, width: UInt16, height: UInt16, fps: UInt16) -> AVCaptureDevice.Format? {
        let matches = device.formats.filter { format in
            let dims = CMVideoFormatDescriptionGetDimensions(format.formatDescription)
            let subtype = CMFormatDescriptionGetMediaSubType(format.formatDescription)
            return dims.width == Int32(width) && dims.height == Int32(height)
                && (subtype == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
                    || subtype == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)
                && format.videoSupportedFrameRateRanges.contains { $0.minFrameRate <= Double(fps) && Double(fps) <= $0.maxFrameRate }
        }
        // Prefer video range and formats without binning or HDR extras.
        return matches.sorted { a, b in
            let av = CMFormatDescriptionGetMediaSubType(a.formatDescription) == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
            let bv = CMFormatDescriptionGetMediaSubType(b.formatDescription) == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
            if av != bv { return av }
            return !a.isVideoBinned && b.isVideoBinned
        }.first
    }

    // MARK: AVCaptureVideoDataOutputSampleBufferDelegate

    func captureOutput(_ output: AVCaptureOutput, didOutput sampleBuffer: CMSampleBuffer, from connection: AVCaptureConnection) {
        onFrame?(sampleBuffer)
    }
}
