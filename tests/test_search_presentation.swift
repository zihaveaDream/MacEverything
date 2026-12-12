import AppKit
import Combine
import CryptoKit
import Darwin
import Foundation
import SwiftUI
@testable import MacEverything

// The probe enters the same hosting tree as the first page and reports when
// AppKit actually draws it. This measures the draw callback, not display scanout.
private final class FirstPageProbe: NSView {
    var didDraw: (() -> Void)?
    override func draw(_ dirtyRect: NSRect) {
        super.draw(dirtyRect)
        didDraw?()
        didDraw = nil
    }
}

private struct DrawProbe: NSViewRepresentable {
    let didDraw: () -> Void
    func makeNSView(context: Context) -> FirstPageProbe {
        let view = FirstPageProbe()
        view.didDraw = didDraw
        return view
    }
    func updateNSView(_ view: FirstPageProbe, context: Context) {}
}

private struct SearchWindow: View {
    @ObservedObject var model: SearchViewModel
    let didDraw: () -> Void

    var body: some View {
        ContentView(viewModel: model, isSelected: true)
            .overlay(alignment: .topLeading) {
                if !model.displayItems.isEmpty {
                    DrawProbe(didDraw: didDraw).frame(width: 1, height: 1)
                }
            }
    }
}

@main
private struct PresentationTests {
    private static let count = 10_000

    // The small v1 import format feeds the actual C++ engine and ObjC bridge.
    // No installed application databases, preferences or file contents are used.
    private static func fixture(_ url: URL) throws {
        var bytes = Data("MEID".utf8)
        func add<T: FixedWidthInteger>(_ value: T) {
            withUnsafeBytes(of: value.littleEndian) { bytes.append(contentsOf: $0) }
        }
        func addString(_ value: String) {
            add(UInt32(value.utf8.count))
            bytes.append(contentsOf: value.utf8)
        }
        add(UInt32(1))
        add(Int64(1_700_000_000))
        add(UInt32(count))
        for i in 0..<count {
            addString(String(format: "fixture-%05d.txt", i))
            addString("/synthetic/section-\(i / 100)")
            add(UInt8(1))
            add(UInt64(i + 1))
            add(Int64(1_700_000_000 - i))
        }
        try bytes.write(to: url, options: .withoutOverwriting)
    }

    @MainActor private static func waitFor(_ label: String, _ predicate: () -> Bool) async {
        let deadline = Date().addingTimeInterval(5)
        while !predicate(), Date() < deadline {
            try? await Task.sleep(nanoseconds: 2_000_000)
        }
        precondition(predicate(), label)
    }

    @MainActor private static func mainCPU() -> Double {
        var info = thread_basic_info()
        var length = mach_msg_type_number_t(MemoryLayout.size(ofValue: info) / MemoryLayout<integer_t>.stride)
        let capacity = Int(length)
        let status = withUnsafeMutablePointer(to: &info) { ptr in
            ptr.withMemoryRebound(to: integer_t.self, capacity: capacity) {
                thread_info(pthread_mach_thread_np(pthread_self()), thread_flavor_t(THREAD_BASIC_INFO), $0, &length)
            }
        }
        precondition(status == KERN_SUCCESS)
        return Double(info.user_time.seconds + info.system_time.seconds) * 1000 +
            Double(info.user_time.microseconds + info.system_time.microseconds) / 1000
    }

    @MainActor static func main() async throws {
        guard let home = ProcessInfo.processInfo.environment["CFFIXED_USER_HOME"],
              home.contains("/.tmp/") else { fatalError("Use an isolated .tmp profile") }
        _ = NSApplication.shared
        let input = URL(fileURLWithPath: home).appendingPathComponent("fixture.bin")
        try fixture(input)
        let bridge = MacSearchBridge()
        precondition(bridge.loadIndex(fromFile: input.path))
        let settings = AppSettings.shared
        settings.indexRoots = [home]
        settings.searchHistoryEnabled = false
        settings.searchAsYouType = true
        settings.startupDisplayMode = .empty
        settings.sortField = .relevance
        settings.maxResults = count
        settings.showPreviewPanel = false
        let service = SearchServiceModel(startImmediately: false)
        service.scanComplete = true
        service.totalRecords = UInt32(count)
        let model = SearchViewModel(service: service, bridge: bridge)
        var start: UInt64 = 0
        var firstPage: UInt64 = 0
        var drawn: UInt64 = 0
        var drawCPU: Double = 0
        var firstSize = 0
        let observation = model.$displayItems.sink { rows in
            if !rows.isEmpty && firstPage == 0 {
                firstPage = DispatchTime.now().uptimeNanoseconds
                firstSize = rows.count
            }
        }
        let contents = NSHostingView(rootView: SearchWindow(model: model) {
            if drawn == 0 {
                drawn = DispatchTime.now().uptimeNanoseconds
                drawCPU = mainCPU()
            }
        })
        let window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 800, height: 600),
                              styleMask: [.titled], backing: .buffered, defer: false)
        window.contentView = contents
        contents.layoutSubtreeIfNeeded()
        window.orderFront(nil)
        defer {
            observation.cancel()
            model.cancelPendingSearch()
            window.orderOut(nil)
            window.contentView = nil
        }
        await waitFor("active field") { window.firstResponder is HighlightedNSTextView }
        let field = window.firstResponder as! HighlightedNSTextView
        let inputCPU = mainCPU()
        start = DispatchTime.now().uptimeNanoseconds
        field.insertText("fixture", replacementRange: NSRange(location: 0, length: 0))
        await waitFor("result paint") { drawn != 0 && !model.isSearching }
        precondition(firstSize == 100 && firstPage >= start && drawn >= firstPage)
        precondition(model.totalMatches == count && model.resultLimitReached)
        precondition(model.displayItems.allSatisfy { $0.name.hasPrefix("fixture-") && $0.databaseID == "local" })
        print(String(format: "first_page_ms=%.6f draw_ms=%.6f bridge_ms=%.6f main_cpu_ms=%.6f total=%d first=%d",
                     Double(firstPage - start) / 1e6, Double(drawn - start) / 1e6,
                     model.queryTimeMs, drawCPU - inputCPU, model.totalMatches, firstSize))
        // Detach the view so loading all pages exercises just the cursor.
        window.orderOut(nil)
        window.contentView = nil
        for _ in 1..<(count / firstSize) where model.hasMoreResults { model.loadMore() }
        precondition(!model.hasMoreResults)
        let expected = bridge.queryResults("fixture", maxResults: UInt32(count), sessionId: 0, databaseID: "")
        precondition(expected.count == count && model.displayItems.count == count)
        for (row, source) in zip(model.displayItems, expected) {
            precondition(row.name == source.name && row.path == source.path && row.size == source.size &&
                row.online == source.online && row.databaseID == source.databaseID &&
                row.databaseName == source.databaseName && row.modTime == source.modTime)
        }
        let sequence = model.displayItems.map(\.id).joined(separator: "\n")
        print("ids=\(SHA256.hash(data: Data(sequence.utf8)).compactMap { String(format: "%02x", $0) }.joined())")
        model.sortBy(.size)
        await waitFor("global size ordering") { !model.isSearching && model.displayItems.first?.size == UInt64(count) }
        precondition(model.displayItems.last?.size == 1)
        model.pathFilter = "/section-42/"
        model.onPathFilterChanged()
        model.findbarFilter = "0421"
        model.onFindbarFilterChanged()
        await waitFor("combined filters") { !model.isSearching && model.totalMatches == 10 }
        precondition(model.displayItems.first?.name == "fixture-04219.txt")
        precondition(model.displayItems.last?.name == "fixture-04210.txt")
        model.pathFilter = ""
        model.onPathFilterChanged()
        model.findbarFilter = ""
        model.onFindbarFilterChanged()
        await waitFor("filter clear") { !model.isSearching && model.totalMatches == count }
        model.select(model.displayItems[0])
        model.select(model.displayItems[1], extending: false, toggling: true)
        model.removeItemFromResults(id: model.displayItems[0].id)
        precondition(model.selectedItemIDs == [model.displayItems[0].id])
        precondition(model.displayItems.count == 100 && model.displayItems.last?.size == 9900)
        model.loadMore()
        precondition(model.displayItems.count == 200 && model.displayItems[100].size == 9899)
        model.sortBy(.path)
        model.searchText = "fixture-08765"
        await waitFor("stale sort cancelled") { !model.isSearching && model.totalMatches == 1 }
        precondition(model.displayItems.first?.name == "fixture-08765.txt")
        print("Presentation checks passed")
    }
}
