<p align="center">
  <img src="MacEverything/Assets.xcassets/AppIcon.appiconset/icon_256.png" alt="MacEverything" width="112" />
</p>

<h1 align="center">MacEverything</h1>
<p align="center"><b>Remember part of a filename? Find the file.</b><br/>Native file search for macOS: names, paths, Chinese initials, and searchable indexes even after you unplug a drive.</p>
<p align="center"><a href="README.md">中文</a> · <b>English</b></p>
<p align="center"><a href="https://github.com/zihaveaDream/MacEverything/releases">Download</a> · <a href="#enhancements-in-this-fork">Enhancements</a> · <a href="#search-cheat-sheet">Search examples</a> · <a href="#choose-what-gets-indexed">Index settings</a> · <a href="#search-inside-files">Content search</a> · <a href="#development-and-validation">Development</a></p>
<p align="center">
  <img src="https://img.shields.io/badge/macOS-14%2B-blue?logo=apple" alt="macOS 14+" />
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-green" alt="MIT License" /></a>
  <img src="https://img.shields.io/badge/interface-中文%20%2F%20English-orange" alt="Chinese and English interface" />
  <img src="https://img.shields.io/badge/MCP-compatible-blueviolet" alt="MCP Compatible" />
</p>

Find a downloaded document, jump to project source, or check which backup drive holds a file. Press **`Option+Space`**, type a fragment, then narrow the results by type, path, date, or size.

This project is developed from [ying-zhang/MacEverything](https://github.com/ying-zhang/MacEverything), extending its search engine and query features with persistent drive indexes, improved startup synchronization, and everyday interaction refinements. This README describes the **current source tree**. Check release notes before downloading; published packages may not include every enhancement yet.

## Download and find your first file

**Requires macOS 14 or later.**

1. Open [Releases](https://github.com/zihaveaDream/MacEverything/releases) and choose the DMG for your Mac: `arm64` for Apple Silicon or `x86_64` for Intel. Available release assets are authoritative; build from source if your architecture has no package.
2. Open the DMG, drag `MacEverything.app` into Applications, and launch that copy.
3. Follow the app's instructions to grant access in System Settings → Privacy & Security → Full Disk Access. Initial scanning time depends on file count, indexed folders, and storage.
4. Press `Option+Space` and try `readme`, `*.pdf`, or part of a filename.

`Option+Space` shows or hides the window. Use `Cmd+,` to change the global shortcut. The gear beside the search field and the menu bar icon both open Settings. Under General you can enable launch at login or hide the Dock icon. To start in the background, use `open -a MacEverything --args --minimized`. After granting disk access, click **Check again**. If access is still restricted, quit and reopen the app. Updating an ad-hoc signed build may require adding the new app copy again. [Permission detection notes](docs/changelog/153-permission-and-database-explanations.md)

## Enhancements in this fork

| Enhancement | What it means for you |
| --- | --- |
| **Separate external drive indexes** | Each identifiable external volume has a separate index. Search all databases, your Mac, or one volume. Volume IDs distinguish drives with identical names. |
| **Search after unplugging** | Saved names and paths remain searchable. Locate the right drive first, then reconnect to open the file. Offline results do not mean the file is readable now. |
| **Local cache first at startup** | The app publishes the searchable local cache before loading external databases, catching up with changes, and building acceleration indexes in the background. |
| **More efficient startup sync** | Duplicate directory rescans are merged, startup changes use bounded batch writes, and repeated Chinese initial conversions are cached. |
| **Database management** | Remove disconnected external databases that are not syncing. This removes saved indexes only, leaving drive files intact; mounted drives must be ejected first. |
| **Ignore installation image volumes** | Mounted DMG/ISO and other temporary image volumes no longer create separate databases. Image files remain searchable locally; older image databases can be cleaned up manually. |
| **Configurable recent changes** | Start with recent changes or an empty list. Set a separate recent-record limit of **100–10,000**, loaded in pages as you scroll. |
| **Better result interaction** | Quick type filters, path filtering, multiple selection, Quick Look, drag and drop, adjustable columns, and zoom; failed file actions provide feedback. |
| **Input and query reliability** | Refined Chinese IME composition, stale query cancellation, shared history across windows, pagination after deletion, and complex filter combinations. |
| **Clearer status** | Recent records are distinguished from search matches, with explanations for offline databases and current-process permission checks. |

These changes build on upstream file search, content indexing, query syntax, HTTP API, and MCP support. Implementation and regression notes: [persistent drive indexes](docs/changelog/150-persistent-volume-indexes.md), [cache and synchronization](docs/changelog/156-instant-cache-sync-database-management.md), and [installation images](docs/changelog/157-ignore-disk-images-align-database-picker.md).

## See the features

These are **actual v1.5.51 windows in the Chinese interface**, showing settings and built-in help. They contain no private file listings or synthetic search results. The app also supports English, following the preferred macOS language.

### Make search fit your habits

In Settings → Search & Results, choose recent changes or an empty list for a blank query. Recent changes default to 100 entries and file searches to 10,000 results. You can set each limit independently from 100 to 10,000. Search as you type is on by default. Turn it off to submit with Return. The same settings control Chinese initial search, path search acceleration, and default matching options. Turning off path acceleration can reduce memory use.

<p align="center"><img src="assets/screenshots/search-settings.jpg" alt="Search settings showing recent-record limits, Chinese initial search, path acceleration, Enter behavior, and matching options" width="760" /></p>

### Start with a word; add conditions when needed

Press `Cmd+?` for examples of Boolean operators, wildcards, extensions, and size filters. The Help menu and search settings also include a separate regular expression reference.

<p align="center"><img src="assets/screenshots/query-help.jpg" alt="Built-in query help with AND, OR, NOT, glob, regex, extension, and size examples" width="650" /></p>

## Less work between searching and opening

- **Names and paths together.** Ordinary words match filenames and full paths. Space-separated terms use AND. Combine a directory fragment with a filename fragment.
- **Chinese initials.** When enabled, try `hyjy` for names such as “会议纪要” (meeting minutes). Chinese and English fragments also work directly.
- **Input and history.** The app highlights query syntax and matching text in results. Press Tab to accept a suggestion from history or a query keyword. Click the clock to reuse an earlier search. In Search & Results you can turn off history, clear it, or change the limit from its default of 200 entries to any value from 0 to 5,000.
- **Matching options.** The `.*`, `Aa`, `W`, and `FN` buttons toggle regex, case sensitivity, whole-word matching, and whole-filename matching. Their shortcuts are `Cmd+R`, `Cmd+I`, `Cmd+B`, and `Cmd+U`, respectively.
- **Refine results.** Choose files, folders, apps, documents, images, code, or archives, then narrow by a path fragment. Settings can reset the quick filter to All when a new query has no matches. `Cmd+F` filters the current results by filename. In content results, it also checks the matching snippets.
- **Keep several searches open.** `Cmd+N` opens an independent search window. `Cmd+T` opens a tab and `Cmd+W` closes the current tab. Select tabs with `Cmd+1…9` or cycle with `Ctrl+Tab` / `Ctrl+Shift+Tab`. Drag tabs to reorder them, or right-click one to close the others or those to its right.

### Work with search results

| In the filename results list | Action |
| --- | --- |
| Select and open | Move with `↑` / `↓`. Double-click or press Return in the list to open. `Cmd+click` toggles individual selections and `Shift+click` selects a range. The bottom bar shows the selection count and combined file size. |
| Locate or preview | `Cmd+double-click` reveals the item in Finder. Content results also support `Cmd+click` to reveal. Space opens Quick Look. `Option+P` toggles an in-window preview that follows the selection. |
| Copy or drag | `Cmd+C` copies the selected files. `Cmd+Shift+C` copies their full paths. The context menu can also copy filenames or open the containing directory in Finder or Terminal. Drag a file to another app to use it there. |
| Rename or trash | `F2` renames a single file. `Cmd+Delete` moves selected items to the Trash. When searching as you type, you can also set Return in the search field to rename a selected file. |

Results are ranked by relevance by default. Click the name, extension, path, size, or modified date header to change the sort order. Right-click a header to choose visible columns, including creation date, access date, and file type. Drag headers to reorder columns after Name. Drag a divider to resize, or double-click it to fit. Appearance controls the accent color and row density. Use `Cmd++` / `Cmd+-` to zoom and `Cmd+0` to reset.

## Search cheat sheet

| Goal | Query |
| --- | --- |
| Name or path fragment | `readme` |
| Both fragments | `project pdf` |
| PDF files | `*.pdf` |
| Several source extensions | `ext:swift;h;cpp` |
| Larger than 1 MB | `size:>1mb` |
| Between 100 KB and 5 MB | `size:100kb..5mb` |
| Documents modified today | `dm:today doc:` |
| Swift files modified in the last seven days | `dm:last7days ext:swift` |
| Folders | `type:folder backup` |
| Include and exclude paths | `config path:Projects nopath:node_modules` |
| Direct children of directories matching the path segments `local/bin` | `/local/bin/*` |
| Exact phrase | `"meeting notes"` |
| Either term, excluding drafts | `<report \| invoice> !draft` |
| Case-sensitive complete name | `case:wfn:"Makefile"` |
| Regex with an extension filter | `regex:"^test_.*" ext:py` |
| Sort PDFs by size and show the path and size in the app | `ext:pdf sort:size columns:path;size` |
| TODO in indexed local file contents | `infile:TODO` |

Other filters include `parent:` (full path of the immediate parent), `depth:` (directory depth), `dc:` (created), `da:` (accessed), `len:` (filename length in UTF-8 bytes), `ww:` (whole word), and `nocase:` (case-insensitive). Date filters accept calendar dates and ranges. Size filters include presets such as `size:large`. In wildcards, `*` matches any length and `?` matches one byte, so `report?.txt` matches `report1.txt`. A leading `~/` expands to your home directory. Non-ASCII queries support NFC/NFD normalization.

Built-in type macros include `audio:`, `video:`, `pic:`, `doc:`, `exe:`, and `zip:`. In Settings → Search Macros, add a name such as `mycode` with the expansion `ext:swift;py;go`, then enter `mycode: report` to search those file types for report. Regex search uses RE2. Quote the expression when adding more filters after it. [Query behavior and examples](docs/architecture-current.md#查询行为)

## Choose what gets indexed

The local index starts with the Applications folders and the Desktop, Downloads, Documents, Pictures, Movies, Music, Public, and iCloud Drive folders that exist on your Mac. If you keep projects elsewhere, add their folders in Settings → Index Scope and rebuild the index.

- **Scope and exclusions.** Add multiple roots, choose whether to include hidden items, system files, and application bundle contents, and exclude folders or name patterns such as `node_modules` and `*.tmp`. After changing scope or exclusions, click **Rebuild Index Now** or press `Cmd+Shift+R`. Index Scope can also restore the defaults.
- **Refresh and maintenance.** Choose live filesystem monitoring or manual refresh. General settings control automatic index maintenance. The search window shows cache loading, scanning, syncing, or live status, along with the indexed item count, memory use, and query time.
- **Index File Info.** Inspect disk usage and record counts for local, external-volume, and content indexes. For the local and content indexes you can also see the paths to the index files and write-ahead logs (WAL).

## Search inside files

1. On first use, **content indexing is enabled and the extension list is empty**. Open Settings → Index File Info → Content Settings, add the extensions you want (for example `md` and `cpp`), and click **Apply** to build the index.
2. In Settings → Search Text Content, set the maximum file size (default 1 MB). Use the main index's folders and exclusions, or narrow the scope within indexed local files. You can also rebuild or clear the content index here. Incremental indexing skips unchanged files.
3. Select **This Mac** or **All databases**, then type `infile:TODO`. Everything after the prefix is the text to find. For example, `infile:meeting notes` searches for those two words together. Results can show highlighted snippets, which you can toggle in Search & Results.

If autocomplete suggests `content:`, type `infile:` to enter content search. A content query needs at least three UTF-8 bytes (one common Chinese character is enough). The app displays up to the smaller of the configured result limit and 200. External volumes support filename and path search only.

## External drives: locate first, reconnect second

The database selector searches all databases, the local Mac, or one volume. Manage Databases shows each volume's ID, last mount location, connection state, and item count (files and folders). Volumes use their UUID when available. After unplugging a volume, you can search and copy its saved names and paths. Reconnect the original drive to open, preview, or change files. On reconnect, the app prioritizes incremental sync.

Databases live under `~/Library/Application Support/com.maceverything.app/`. Use Manage Databases to remove unwanted offline indexes. Mounted installation images are ignored; older image databases are retained until you remove them.

## Connect AI tools and scripts

### MCP

The built-in [Model Context Protocol](https://modelcontextprotocol.io/) server supports configuring clients such as Claude Code, Cursor, and Claude Desktop through the application menu.

| Tool | Purpose |
| --- | --- |
| `search_files` | Search names and paths |
| `search_content` | Search indexed local file contents |
| `recent_files` | Get recently modified records |
| `index_status` | Inspect index status and statistics |

Clients launch `MacEverythingMCP` over stdio. It connects to the running local HTTP service. The configuration created by the app uses the default port. If you change the HTTP port, set matching `args` in the client configuration, for example `["--port", "19861"]`.

### Local HTTP API

The desktop app enables HTTP on the local loopback address at port `19860` by default. Use Settings → General → HTTP API to disable it or choose a port from 1024 to 65535. These examples use the default port.

```bash
curl 'http://localhost:19860/api/search?q=readme&limit=10'
curl 'http://localhost:19860/api/search/content?q=TODO'
curl 'http://localhost:19860/api/recent?limit=20'
curl 'http://localhost:19860/api/databases'
curl 'http://localhost:19860/api/status'
```

Get an ID from `/api/databases`, then use `database=<id>` to scope file searches or recent records. File results include `databaseID`, `databaseName`, and `online`. Both search endpoints and recent records accept `limit`, with a default of 100 and a maximum of 10,000.

| Service and index management | Endpoints |
| --- | --- |
| Check service health or local index memory usage | `GET /api/health`, `GET /api/memory` |
| Read or update indexed extensions and maximum file size | `GET /api/content/config`, `POST /api/content/config` |
| Rebuild the file index or the content index | `POST /api/index/rebuild`, `POST /api/content/rebuild` |

Indexing and search run locally. Connected AI clients determine how they handle returned data. [Full HTTP parameters and responses (Chinese)](docs/architecture-current.md#http-接口与错误)

## Performance with reproducible evidence

The engine combines name/path Trigram indexes, extension indexes, SoA layouts, and SIMD. FSEvents tracks changes; snapshots and a WAL preserve indexes. Startup publishes cached records before background synchronization. Actual latency depends on file count, query selectivity, permissions, storage, and cache state.

The [2026-09-08 startup experiment](benchmarks/bench_local_startup.md) used a separate fixture of **20,000 files and 1,000 directories**, alternating three runs before and after optimization:

| Metric (median of three runs) | Before | After |
| --- | ---: | ---: |
| Old-cache repair: sync and acceleration indexes complete | 1,790.834 ms | 330.463 ms |
| Unchanged restart: sync and acceleration indexes complete | 354.522 ms | 64.485 ms |

This is a Core working-tree comparison with warm file caches. It excludes window creation, is not an upstream release comparison, and does not predict full-disk scanning times. The benchmark document includes reproduction steps, all samples, and correctness checks. More historical data: [search benchmarks](docs/benchmark/README.md) and [string search report](docs/string_search_benchmark_report.md).

## Development and validation

Builds require macOS 14+, full Xcode 15+, RE2, and Abseil. The release script checks the architecture and minimum macOS version of the app, MCP executable, and bundled libraries. Set `RE2_DEPENDENCY_ROOT` to use an existing compatible prefix. The script can also build pinned dependencies from source with CMake.

```bash
git clone https://github.com/zihaveaDream/MacEverything.git
cd MacEverything
brew install cmake

# Build one architecture, or pass both arm64 and x86_64
scripts/build-release-dmgs.sh arm64
# On Intel: scripts/build-release-dmgs.sh x86_64
```

Packages are saved in `artifacts/` and include the libraries the app needs. Pushing a version tag starts GitHub Actions. Both architectures are tested and built before the two DMGs are attached to the same Release. The workflow uses release notes matching the tag when available. [v1.5.52 release notes (Chinese)](docs/releases/v1.5.52.md)

For local development, prepare the native Homebrew dependencies before running the `make` commands below.

```bash
brew install re2 abseil
scripts/prepare-re2-deps.sh third_party/re2
```

The headless daemon can serve searches and the HTTP API independently. Use `--root` to choose the scan directory (default `/`), `--port` for the listening port, and `--cache-dir` and `--log-dir` for storage. This example uses a different port from the desktop app's default.

```bash
make daemon
./maceverything-daemon --port 19861 --root "$HOME/Documents"
```

Validation commands:

```bash
make test-fast       # Native fast tests, bridge, Swift, and resources
make test-slow       # Slower scan, event, and end-to-end checks
make test-all        # All core tests
make test-portable   # Portable logic checks; also supports Linux
```

Core coverage includes queries, content search, persistence recovery, volume isolation, offline restarts, event synchronization, and cancellation. Swift checks cover input, history, pagination, and permission probing. Real FSEvents, physical drives, and GUI behavior still require macOS validation.

| Directory | Contents |
| --- | --- |
| `MacEverything/App/` | SwiftUI interface, settings, windows, file actions |
| `MacEverything/Bridge/` | Objective-C++ interoperability |
| `MacEverything/Core/` | C++20 search, scanning, indexing, persistence |
| `MacEverything/CLI/` | Daemon and MCP |
| `tests/`, `MacEverythingUITests/` | Regression and UI tests |
| `scripts/` | Builds, packaging, and checks |
| `docs/`, `benchmarks/` | Architecture, changes, reproducible experiments |

Further reading: [project guide](docs/project-guide.md), [current architecture](docs/architecture-current.md), [changelog](docs/changelog/README.md), and [validation](docs/optimization/validation.md). Issues and pull requests are welcome. Include the app version, macOS version, chip type, and reproduction steps; remove private paths and file contents.

## License

Released under the [MIT License](LICENSE). If MacEverything makes files easier to find, consider starring the project or sharing your feedback.

## 🙏 Acknowledgements

Thank you to [ying-zhang/MacEverything](https://github.com/ying-zhang/MacEverything) for the foundation of this fork, and to upstream projects and all contributors for their work on the search engine, interface, and tool integrations.

Thank you to [Everything](https://www.voidtools.com/) for inspiring the file search experience and query syntax.

Thank you to the [linuxdo](https://linux.do/) community for discussions, sharing, and feedback that make project iteration more efficient.
