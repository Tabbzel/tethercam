import AVFoundation
import AVKit
import UIKit

/// Draws camera frames in an AVSampleBufferDisplayLayer for the on-screen preview. It also owns
/// a transparent, 0.1 pt tall video-call PiP window: iOS only keeps the camera alive in the
/// background while PiP is active, and at this size the PiP window is not visible.
final class VideoPreviewRenderer: NSObject, AVPictureInPictureControllerDelegate, @unchecked Sendable {
    let layer = AVSampleBufferDisplayLayer()
    private let pipView = PiPDisplayView()
    private var pip: AVPictureInPictureController?
    private var pipContent: AVPictureInPictureVideoCallViewController?
    private var attached = false
    private let stateLock = NSLock()
    private var _pipActive = false

    /// Called on the main queue when the background PiP starts or stops.
    var onPiPChange: ((Bool) -> Void)?

    var pipActive: Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        return _pipActive
    }

    private var pipLayer: AVSampleBufferDisplayLayer {
        pipView.layer as! AVSampleBufferDisplayLayer
    }

    override init() {
        super.init()
        layer.videoGravity = .resizeAspectFill
        layer.backgroundColor = UIColor.black.cgColor
    }

    /// Puts the preview layer into its view and prepares the hidden background PiP.
    /// Main thread only.
    func attach(to view: UIView) {
        layer.frame = view.bounds
        if layer.superlayer !== view.layer { view.layer.addSublayer(layer) }
        guard !attached else { return }
        attached = true
        setupPiP(sourceView: view)
    }

    private func setupPiP(sourceView: UIView) {
        guard AVPictureInPictureController.isPictureInPictureSupported() else { return }
        let content = AVPictureInPictureVideoCallViewController()
        // 0.1 pt high: the PiP window is active for iOS, but has no visible picture.
        let size = CGSize(width: 320, height: 0.1)
        content.preferredContentSize = size
        content.view.frame = CGRect(origin: .zero, size: size)
        content.view.backgroundColor = .clear
        content.view.isOpaque = false
        content.view.layer.backgroundColor = UIColor.clear.cgColor
        content.view.layer.isOpaque = false
        content.view.clipsToBounds = true
        pipView.frame = content.view.bounds
        pipView.autoresizingMask = [.flexibleWidth, .flexibleHeight]
        pipView.backgroundColor = .clear
        pipView.isOpaque = false
        pipView.isUserInteractionEnabled = false
        pipLayer.videoGravity = .resizeAspectFill
        content.view.addSubview(pipView)
        pipContent = content

        let source = AVPictureInPictureController.ContentSource(
            activeVideoCallSourceView: sourceView, contentViewController: content)
        let controller = AVPictureInPictureController(contentSource: source)
        controller.delegate = self
        // Swiping home starts the hidden PiP automatically instead of stopping capture.
        controller.canStartPictureInPictureAutomaticallyFromInline = true
        controller.requiresLinearPlayback = true
        pip = controller
    }

    /// Starts the hidden PiP. Call on the main queue while the app is still active.
    func startPiP() {
        guard let pip, !pip.isPictureInPictureActive else { return }
        pip.startPictureInPicture()
    }

    /// Stops the hidden PiP, e.g. after the user returns to the app.
    func stopPiP() {
        guard let pip, pip.isPictureInPictureActive else { return }
        pip.stopPictureInPicture()
    }

    /// Shows one camera frame. Called on the capture queue for every frame.
    func display(_ buffer: CMSampleBuffer) {
        if let attachments = CMSampleBufferGetSampleAttachmentsArray(buffer, createIfNecessary: true) {
            let list = attachments as NSArray
            if let dict = list.firstObject as? NSMutableDictionary {
                dict[kCMSampleAttachmentKey_DisplayImmediately as NSString] = true
            }
        }
        enqueue(buffer, to: layer)
        if pipActive { enqueue(buffer, to: pipLayer) }
    }

    private func enqueue(_ buffer: CMSampleBuffer, to target: AVSampleBufferDisplayLayer) {
        if target.status == .failed { target.flush() }
        target.enqueue(buffer)
    }

    private func setPiPActive(_ active: Bool) {
        stateLock.lock()
        _pipActive = active
        stateLock.unlock()
        let notify: () -> Void = { [weak self] in self?.onPiPChange?(active) }
        if Thread.isMainThread { notify() } else { DispatchQueue.main.async(execute: notify) }
    }

    // MARK: AVPictureInPictureControllerDelegate

    func pictureInPictureControllerDidStartPictureInPicture(_ pictureInPictureController: AVPictureInPictureController) {
        if let content = pipContent {
            pipView.frame = content.view.bounds
        }
        setPiPActive(true)
    }

    func pictureInPictureController(_ pictureInPictureController: AVPictureInPictureController,
                                    failedToStartPictureInPictureWithError error: Error) {
        NSLog("[tethercam] background PiP failed: \(error.localizedDescription)")
        setPiPActive(false)
    }

    func pictureInPictureControllerDidStopPictureInPicture(_ pictureInPictureController: AVPictureInPictureController) {
        setPiPActive(false)
    }

    func pictureInPictureController(_ pictureInPictureController: AVPictureInPictureController,
                                    restoreUserInterfaceForPictureInPictureStopWithCompletionHandler completionHandler: @escaping (Bool) -> Void) {
        completionHandler(true)
    }
}

/// Hosts the PiP render layer; layout is handled by UIKit (CALayer.autoresizingMask is unavailable on iOS).
private final class PiPDisplayView: UIView {
    override class var layerClass: AnyClass { AVSampleBufferDisplayLayer.self }
}
