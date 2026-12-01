import SwiftUI
import AppKit

struct ContentResultRow: View {
    let item: ContentFileItem
    let hints: [HighlightHint]
    var isSelected = false
    var onSelect: (() -> Void)?
    var onDelete: (() -> Void)?
    @ObservedObject private var settings = AppSettings.shared
    @State private var isHovered = false

    private var zoom: CGFloat { CGFloat(settings.viewZoomLevel) }

    var body: some View {
        let dense = settings.resultDensity == .compact
        let iconSize = (dense ? 20 : 24) * zoom
        HStack(spacing: 8) {
            fileIcon(for: item.filePath)
                .resizable()
                .aspectRatio(contentMode: .fit)
                .frame(width: iconSize, height: iconSize)

            VStack(alignment: .leading, spacing: (dense ? 1 : 3) * zoom) {
                HStack(spacing: 6) {
                    Text(item.fileName)
                        .font(.system(size: 15 * zoom))
                        .fontWeight(.medium)
                        .foregroundColor(.primary)
                        .lineLimit(1)
                        .help(item.fileName)

                    if settings.showPath {
                        Text(directoryPath(item.filePath))
                            .font(.system(size: 13 * zoom))
                            .foregroundColor(.secondary)
                            .lineLimit(1)
                            .truncationMode(.middle)
                            .help(directoryPath(item.filePath))
                    }
                }

                if settings.showContentSnippets {
                    highlightMatches(in: item.snippet, hints: hints, font: .system(size: 11 * zoom), color: .secondary)
                        .lineLimit(dense ? 1 : 2)
                }
            }

            Spacer()
        }
        .padding(.vertical, (dense ? 2 : 5) * zoom)
        .padding(.horizontal, 6)
        .background(
            RoundedRectangle(cornerRadius: 6)
                .fill(isSelected ? Color.accentColor.opacity(0.22) : (isHovered ? Color.accentColor.opacity(0.12) : Color.clear))
        )
        .contentShape(Rectangle())
        .onHover { hovering in
            isHovered = hovering
        }
        .contextMenu {
            Button(L10n.tr("Open")) { openFile() }
            Button(L10n.tr("Reveal in Finder")) { revealInFinder() }
            Button(L10n.tr("Open in Finder")) { openInFinder() }
            Button(L10n.tr("Quick Look")) { quickLook() }
            Divider()
            Button(L10n.tr("Copy File")) { copyFile() }
            Button(L10n.tr("Copy Filename")) { copyFilename() }
            Button(L10n.tr("Copy Path")) {
                NSPasteboard.general.clearContents()
                NSPasteboard.general.setString(item.filePath, forType: .string)
            }
            Divider()
            Button(L10n.tr("Move to Trash")) { trashFile() }
            Button(L10n.tr("Open in Terminal")) { openInTerminal() }
        }
        .onDrag {
            return NSItemProvider(object: NSURL(fileURLWithPath: item.filePath))
        }
        .onTapGesture(count: 2) {
            if NSEvent.modifierFlags.contains(.command) {
                revealInFinder()
            } else {
                openFile()
            }
        }
        .onTapGesture(count: 1) {
            onSelect?()
            if NSEvent.modifierFlags.contains(.command) {
                revealInFinder()
            }
        }
        .accessibilityIdentifier("contentResultRow")
        .accessibilityLabel(item.fileName + ", " + item.filePath)
        .accessibilityAddTraits(isSelected ? .isSelected : [])
    }

    private func directoryPath(_ fullPath: String) -> String {
        if let range = fullPath.range(of: "/", options: .backwards) {
            return String(fullPath[fullPath.startIndex..<range.lowerBound])
        }
        return fullPath
    }

    private func fileIcon(for path: String) -> Image {
        Image(nsImage: FileIconCache.shared.icon(forPath: path))
    }

    private func openFile() {
        FileActions.open(URL(fileURLWithPath: item.filePath))
    }

    private func revealInFinder() {
        NSWorkspace.shared.selectFile(item.filePath, inFileViewerRootedAtPath: "")
    }

    private func openInFinder() {
        FileActions.open(URL(fileURLWithPath: directoryPath(item.filePath)))
    }



    private func copyFile() {
        NSPasteboard.general.clearContents()
        NSPasteboard.general.writeObjects([NSURL(fileURLWithPath: item.filePath)])
    }

    private func copyFilename() {
        NSPasteboard.general.clearContents()
        NSPasteboard.general.setString(item.fileName, forType: .string)
    }

    private func trashFile() {
        if FileActions.trash([URL(fileURLWithPath: item.filePath)]).contains(item.filePath) { onDelete?() }
    }

    private func openInTerminal() {
        FileActions.openTerminal(at: (item.filePath as NSString).deletingLastPathComponent)
    }

    private func quickLook() {
        QuickLookPreviewController.shared.open(urls: [URL(fileURLWithPath: item.filePath)])
    }
}
