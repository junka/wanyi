import SwiftUI
import UIKit

enum ImageAttachment {
    /// Claude downsizes longer edges anyway; sending more only costs upload
    /// time and tokens.
    static let maxDimension: CGFloat = 1568

    /// Scaled to fit maxDimension at scale 1, with orientation baked in.
    static func prepare(_ image: UIImage) -> UIImage {
        let size = image.size
        let longest = max(size.width, size.height)
        let factor = longest > maxDimension ? maxDimension / longest : 1
        let target = CGSize(width: (size.width * factor).rounded(), height: (size.height * factor).rounded())
        let format = UIGraphicsImageRendererFormat.default()
        format.scale = 1
        format.opaque = true
        return UIGraphicsImageRenderer(size: target, format: format).image { _ in
            image.draw(in: CGRect(origin: .zero, size: target))
        }
    }

    /// JPEG within the bridge's per-image limit, or nil.
    static func jpeg(_ image: UIImage) -> Data? {
        let limit = Int(Agent.maxImageBytes)
        for quality in [0.8, 0.6, 0.4] as [CGFloat] {
            if let data = image.jpegData(compressionQuality: quality), data.count <= limit {
                return data
            }
        }
        return nil
    }
}

/// System camera capture.
struct CameraPicker: UIViewControllerRepresentable {
    let onImage: (UIImage) -> Void
    @Environment(\.dismiss) private var dismiss

    static var isAvailable: Bool { UIImagePickerController.isSourceTypeAvailable(.camera) }

    func makeUIViewController(context: Context) -> UIImagePickerController {
        let picker = UIImagePickerController()
        picker.sourceType = .camera
        picker.delegate = context.coordinator
        return picker
    }

    func updateUIViewController(_ controller: UIImagePickerController, context: Context) {}

    func makeCoordinator() -> Coordinator { Coordinator(self) }

    @MainActor
    final class Coordinator: NSObject, UIImagePickerControllerDelegate, UINavigationControllerDelegate {
        private let parent: CameraPicker

        init(_ parent: CameraPicker) { self.parent = parent }

        func imagePickerController(_ picker: UIImagePickerController,
                                   didFinishPickingMediaWithInfo info: [UIImagePickerController.InfoKey: Any]) {
            if let image = info[.originalImage] as? UIImage {
                parent.onImage(image)
            }
            parent.dismiss()
        }

        func imagePickerControllerDidCancel(_ picker: UIImagePickerController) {
            parent.dismiss()
        }
    }
}

/// A row of image thumbnails, optionally removable.
struct ImageStrip: View {
    let images: [UIImage]
    var size: CGFloat = 64
    var onRemove: ((Int) -> Void)?

    var body: some View {
        ScrollView(.horizontal, showsIndicators: false) {
            HStack(spacing: 8) {
                ForEach(Array(images.enumerated()), id: \.offset) { index, image in
                    Image(uiImage: image)
                        .resizable()
                        .scaledToFill()
                        .frame(width: size, height: size)
                        .clipShape(RoundedRectangle(cornerRadius: 8))
                        .overlay(alignment: .topTrailing) {
                            if let onRemove {
                                Button { onRemove(index) } label: {
                                    Image(systemName: "xmark.circle.fill")
                                        .symbolRenderingMode(.palette)
                                        .foregroundStyle(.white, .black.opacity(0.6))
                                }
                                .offset(x: 4, y: -4)
                                .accessibilityLabel("移除图片")
                            }
                        }
                }
            }
            .padding(.top, onRemove == nil ? 0 : 4)
        }
    }
}
