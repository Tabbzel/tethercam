import AVFoundation
import UIKit

/// Draws camera frames in an AVSampleBufferDisplayLayer for the on-screen preview.
final class VideoPreviewRenderer: @unchecked Sendable {
    let layer = AVSampleBufferDisplayLayer()
    init() {
        layer.videoGravity = .resizeAspectFill
        layer.backgroundColor = UIColor.black.cgColor
    }

    /// Puts the preview layer into its view. Main thread only.
    func attach(to host: CALayer) {
        layer.frame = host.bounds
        if layer.superlayer !== host { host.addSublayer(layer) }
    }

    /// Shows one camera frame. Called on the capture queue for every frame.
    func display(_ buffer: CMSampleBuffer) {
        if layer.status == .failed { layer.flush() }
        if let attachments = CMSampleBufferGetSampleAttachmentsArray(buffer, createIfNecessary: true) {
            let list = attachments as NSArray
            if let dict = list.firstObject as? NSMutableDictionary {
                dict[kCMSampleAttachmentKey_DisplayImmediately as NSString] = true
            }
        }
        layer.enqueue(buffer)
    }
}
