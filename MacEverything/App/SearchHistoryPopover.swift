import SwiftUI

struct SearchHistoryPopoverContent: View {
    let entries: [SearchHistoryStore.Entry]
    let onSelect: (String) -> Void

    @State private var hoveredId: String?

    var body: some View {
        VStack(spacing: 0) {
            if entries.isEmpty {
                Text(L10n.tr("No search history"))
                    .foregroundColor(.secondary)
                    .font(.system(size: 13))
                    .frame(maxWidth: .infinity, minHeight: 60)
            } else {
                ScrollView {
                    LazyVStack(spacing: 0) {
                        ForEach(entries, id: \.query) { entry in
                            historyRow(entry)
                        }
                    }
                }
                .frame(maxHeight: 320)
            }
        }
        .frame(width: 320)
        .padding(.vertical, 4)
    }

    @ViewBuilder
    private func historyRow(_ entry: SearchHistoryStore.Entry) -> some View {
        Button {
            onSelect(entry.query)
        } label: {
            HStack {
                Image(systemName: "magnifyingglass")
                    .font(.system(size: 11))
                    .foregroundColor(.secondary)
                Text(entry.query)
                    .font(.system(size: 13))
                    .lineLimit(1)
                    .truncationMode(.tail)
                Spacer()
                if entry.count > 1 {
                    Text("×\(entry.count)")
                        .font(.system(size: 11, weight: .medium))
                        .foregroundColor(.secondary)
                        .padding(.horizontal, 5)
                        .padding(.vertical, 1)
                        .background(
                            RoundedRectangle(cornerRadius: 4)
                                .fill(Color.secondary.opacity(0.12))
                        )
                }
            }
            .padding(.horizontal, 10)
            .padding(.vertical, 6)
            .contentShape(Rectangle())
            .background(
                RoundedRectangle(cornerRadius: 4)
                    .fill(hoveredId == entry.query ? Color.accentColor.opacity(0.1) : Color.clear)
            )
        }
        .buttonStyle(.plain)
        .onHover { isHovered in
            hoveredId = isHovered ? entry.query : nil
        }
    }
}
