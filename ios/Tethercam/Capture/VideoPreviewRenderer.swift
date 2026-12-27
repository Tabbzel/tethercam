import AVFoundation
import AVKit
import UIKit

/// Draws camera frames in an AVSampleBufferDisplayLayer. The same layer is the inline preview and
/// the source of the Picture in Picture window that keeps capture alive while the app is in the
/// background (iOS 18+ with the VoIP background mode and multitasking camera access).
final class VideoPreviewRenderer: NSObject, AVPictureInPictureControllerDelegate,
    AVPictureInPictureSampleBufferPlaybackDelegate, @unchecked Sendable {
    let layer = AVSampleBufferDisplayLayer()
    private var pip: AVPictureInPictureController?
    private var attached = false

    override init() {
        super.init()
        layer.videoGravity = .resizeAspectFill
        layer.backgroundColor = UIColor.black.cgColor
    }

    /// Puts the layer into the preview view and prepares Picture in Picture. Main thread only.
    func attach(to host: CALayer) {
        layer.frame = host.bounds
        layer.autoresizingMask = [.layerWidthSizable, .layerHeightSizable]
        if layer.superlayer !== host { host.addSublayer(layer) }
        guard !attached else { return }
        attached = true
        guard AVPictureInPictureController.isPictureInPictureSupported() else { return }
        let source = AVPictureInPictureController.ContentSource(sampleBufferDisplayLayer: layer, playbackDelegate: self)
        guard let controller = AVPictureInPictureController(contentSource: source) else { return }
        controller.delegate = self
        // Swiping home shrinks the preview to the PiP window instead of stopping capture.
        controller.canStartPictureInPictureAutomaticallyFromInline = true
        // A live camera feed has nothing to seek or skip.
        controller.requiresLinearPlayback = true
        pip = controller
    }

    /// Shows one camera frame. Called on the capture queue for every frame.
    func display(_ buffer: CMSampleBuffer) {
        if layer.status == .failed { layer.flush() }
        if let attachments = CMSampleBufferGetSampleAttachmentsArray(buffer, createIfNecessary: true) {
            let list = attachments as NSArray
            if let dict = list.firstObject as? NSMutableDictionary {
                dict[kCMSampleAttachmentKey_DisplayImmediately as NSString] = kCFBooleanTrue
            }
        }
        layer.enqueue(buffer)
    }

    // MARK: AVPictureInPictureSampleBufferPlaybackDelegate

    func pictureInPictureController(_ pictureInPictureController: AVPictureInPictureController, setPlaying playing: Bool) {}

    func pictureInPictureControllerTimeRangeForPlayback(_ pictureInPictureController: AVPictureInPictureController) -> CMTimeRange {
        // Live feed: an endless range and never paused.
        CMTimeRange(start: .zero, duration: .positiveInfinity)
    }

    func pictureInPictureControllerIsPlaybackPaused(_ pictureInPictureController: AVPictureInPictureController) -> Bool {
        false
    }

    func pictureInPictureController(_ pictureInPictureController: AVPictureInPictureController,
                                    didTransitionToRenderSize newRenderSize: CMVideoDimensions) {}

    func pictureInPictureController(_ pictureInPictureController: AVPictureInPictureController,
                                    skipByInterval skipInterval: CMTime, completion completionHandler: @escaping () -> Void) {
        completionHandler()
    }

    // MARK: AVPictureInPictureControllerDelegate

    func pictureInPictureControllerDidStartPictureInPicture(_ pictureInPictureController: AVPictureInPictureController) {
        NSLog("[tethercam] Picture in Picture started")
    }

    func pictureInPictureController(_ pictureInPictureController: AVPictureInPictureController,
                                    failedToStartPictureInPictureWithError error: Error) {
        NSLog("[tethercam] Picture in Picture failed: \(error.localizedDescription)")
    }

    func pictureInPictureControllerDidStopPictureInPicture(_ pictureInPictureController: AVPictureInPictureController) {
        NSLog("[tethercam] Picture in Picture stopped")
    }

    func pictureInPictureController(_ pictureInPictureController: AVPictureInPictureController,
                                    restoreUserInterfaceForPictureInPictureStopWithCompletionHandler completionHandler: @escaping (Bool) -> Void) {
        completionHandler(true)
    }
}
