import SwiftUI
import Combine

@MainActor
class SearchOptions: ObservableObject {
    static let shared = SearchOptions()

    @Published var isRegex: Bool = AppSettings.shared.snapshot.defaultRegex {
        didSet {
            if isRegex {
                isWholeWord = false
                isMatchFilename = false
                RegexHelpWindowController.shared.showFirstUseIfNeeded()
            }
        }
    }
    @Published var isCaseSensitive: Bool = AppSettings.shared.snapshot.defaultCaseSensitive
    @Published var isWholeWord: Bool = AppSettings.shared.snapshot.defaultWholeWord {
        didSet {
            if isWholeWord {
                isRegex = false
                isMatchFilename = false
            }
        }
    }
    @Published var isMatchFilename: Bool = AppSettings.shared.snapshot.defaultMatchFilename {
        didSet {
            if isMatchFilename {
                isRegex = false
                isWholeWord = false
            }
        }
    }

    private init() {}

    var hasActiveOptions: Bool {
        isRegex || isCaseSensitive || isWholeWord || isMatchFilename
    }

    /// Build query string with prefixes for the C++ engine
    func buildQuery(_ keyword: String) -> String {
        guard !keyword.isEmpty else { return keyword }
        let expanded = expandMacros(keyword)
        var prefix = ""
        if isRegex { prefix += "regex:" }
        if isCaseSensitive { prefix += "case:" }
        if isWholeWord { prefix += "ww:" }
        if isMatchFilename { prefix += "wfn:" }
        return prefix + expanded
    }

    /// Expand user-defined search macros (e.g., "mycode:" → "ext:swift;py;go")
    private func expandMacros(_ query: String) -> String {
        let macros = AppSettings.shared.searchMacros
        guard !macros.isEmpty else { return query }
        var result = query
        for (name, expansion) in macros {
            let token = name.hasSuffix(":") ? name : name + ":"
            result = result.replacingOccurrences(of: token, with: expansion)
        }
        return result
    }
}

struct SearchOptionBadges: View {
    @ObservedObject var options: SearchOptions

    var body: some View {
        HStack(spacing: 4) {
            badge(".*", color: .purple, isOn: options.isRegex) { options.isRegex.toggle() }
            badge("Aa", color: .orange, isOn: options.isCaseSensitive) { options.isCaseSensitive.toggle() }
            badge("W", color: .blue, isOn: options.isWholeWord) { options.isWholeWord.toggle() }
            badge("FN", color: .green, isOn: options.isMatchFilename) { options.isMatchFilename.toggle() }
        }
    }

    private func badge(_ text: String, color: Color, isOn: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Text(text)
                .font(.system(size: 11, weight: .bold, design: .monospaced))
                .foregroundColor(isOn ? .white : .secondary)
                .padding(.horizontal, 5)
                .padding(.vertical, 2)
                .background(
                    RoundedRectangle(cornerRadius: 4)
                        .fill(isOn ? color : Color(nsColor: .separatorColor).opacity(0.3))
                )
        }
        .buttonStyle(.plain)
        .help(badgeHelp(text))
    }

    private func badgeHelp(_ text: String) -> String {
        switch text {
        case ".*": return L10n.tr("Regex")
        case "Aa": return L10n.tr("Case Sensitive")
        case "W":  return L10n.tr("Whole Word")
        case "FN": return L10n.tr("Match Filename Only")
        default:   return ""
        }
    }
}
