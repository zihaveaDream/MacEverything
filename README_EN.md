<div align="center">

<img src="MacEverything/Assets.xcassets/AppIcon.appiconset/icon_256.png" alt="MacEverything app icon" width="88" height="88">

# MacEverything

**Search your Mac by filename, path or Chinese initials. Find out which backup drive holds a file even after you unplug it.**

[简体中文](README.md) · English

[![Version 1.5.52](https://img.shields.io/badge/version-v1.5.52-186658?style=flat-square)](docs/releases/v1.5.52.md)
[![macOS 14+](https://img.shields.io/badge/macOS-14%2B-30343B?style=flat-square&logo=apple)](#installation)
[![MIT](https://img.shields.io/badge/License-MIT-46759B?style=flat-square)](LICENSE)

[Download for Apple Silicon](https://github.com/zihaveaDream/MacEverything/releases/download/v1.5.52/MacEverything-arm64.dmg) · [Download for Intel](https://github.com/zihaveaDream/MacEverything/releases/download/v1.5.52/MacEverything-x86_64.dmg)

[Highlights](#highlights) · [Screenshots](#screenshots) · [Features](#features) · [Search syntax](#search-cheat-sheet) · [HTTP & MCP](#local-http-api-and-mcp) · [Development](#development-and-validation) · [Acknowledgements](#acknowledgements)

</div>

## Highlights

| When you need to… | How MacEverything helps |
| --- | --- |
| Find the backup drive that holds a file | Search every saved volume at once or pick one from the database selector. Offline matches show the drive name and last known path. Volume IDs keep identically named drives separate. |
| Get back to work after a restart | A saved local index becomes searchable while external indexes load and changes sync in the background. Version 1.5.52 shows when the app is restoring the cache and speeds up change-log recovery on large indexes. |
| Keep two searches open | Each tab keeps its query, results and selection. The title follows the query. Preview the selected file beside the list with `Option+P`. |
| Reuse a frequent search | Save an extension or path filter as a named macro, or recall an earlier query from the history button. For Chinese filenames, `hyjy` can find “会议纪要” when pinyin initials are enabled. |

## Screenshots

These windows show v1.5.52 in Simplified Chinese. The demo index contains copies of project source files and documentation in a temporary folder. Settings use a separate profile with the defaults.

### Filename search

Searching for `search ext:swift` returns nine matches from 206 demo records. Click a screenshot to see it at full size.

<p align="center"><a href="assets/screenshots/search-window.png"><img src="assets/screenshots/search-window.png" width="880" alt="Swift filename results for SearchInput, SearchOptions and related files, with their paths, extensions and sizes"></a></p>

### Settings and syntax help

| Search & Results · recent changes, Return behavior and matching modes | Search Syntax Help · Boolean expressions, wildcards and RE2 |
| :---: | :---: |
| [<img src="assets/screenshots/search-options.png" width="430" alt="Search and results settings">](assets/screenshots/search-options.png) | [<img src="assets/screenshots/syntax-guide.png" width="430" alt="Built-in search syntax guide">](assets/screenshots/syntax-guide.png) |

## Installation

1. Download the DMG for your chip. In **About This Mac**, an Apple M-series chip uses the Apple Silicon build and an Intel processor uses the Intel build. Both require **macOS 14 or later**.
2. Open the DMG, drag **MacEverything** to **Applications**, and launch that copy. If prompted, grant access in **System Settings → Privacy & Security → Full Disk Access**. Click **Check again** in the app. If access is still restricted, quit and reopen it. After updating an ad-hoc signed build, you may need to add the updated app copy again.
3. Press **`Option+Space`** to show or hide search. Try `readme` or `*.pdf`. For a folder outside the default index, add it under **Settings → Index Scope** and rebuild the index.

The gear beside the search field and the menu bar icon open Settings. `Cmd+,` changes the global shortcut. Under **General**, you can turn on launch at login or hide the Dock icon. To launch in the background, use `open -a MacEverything --args --minimized`. The interface supports English and Simplified Chinese. [Release notes](docs/releases/v1.5.52.md)

## Features

### Drives and indexing

- **Choose a database.** Search all databases, This Mac or one volume. After ejecting a drive you can still find and copy saved names and paths. Reconnect the same volume to open, preview or edit files. If its name or mount point changes, the index updates the paths on reconnect.
- **Manage saved drives.** Manage Databases shows the volume ID, mount location, item count and connection state. You can delete the index of a disconnected volume once syncing has finished. The files on the drive stay intact. Mounted disk images such as DMGs and ISOs are skipped. Saved indexes live in `~/Library/Application Support/com.maceverything.app/`.
- **Set the scope.** The local defaults include Applications, standard user folders and iCloud Drive where available. Add roots, exclude directories or filename patterns such as `*.tmp`, and choose whether to index hidden items, system files and application bundle contents. Rebuild after changing scope or exclusions with `Cmd+Shift+R`. Index Scope can also restore the defaults.
- **Monitor changes.** Choose real-time monitoring or manual refresh, and toggle automatic maintenance in General. The search window shows progress, indexed items, index memory use and query time. **Index File Info** shows per-index disk usage, item counts and local index and log paths.
- **Reconnect and recover.** You can index a specific folder on an external volume. On reconnect, the app uses filesystem events to catch up, batches repeated rescans and keeps saved entries if a scan is interrupted. When upgrading from an older combined index, it backs up the old files and preserves volume records with unknown IDs in an offline legacy database. [Volume indexes and migration](docs/changelog/150-persistent-volume-indexes.md)

### Search and multitasking

- Type part of a name or path. A space joins terms with AND. Narrow results with a path fragment or the Files, Folders, Apps, Documents, Images, Code and Archives filters. You can reset the type filter automatically if a new search finds nothing. `Cmd+F` filters current results by name and, for content searches, by snippet.
- **Search & Results** controls search-as-you-type or Return to submit, pinyin initials, path search acceleration and default match modes. For an empty query, show recent changes or an empty list. The recent list defaults to 100 items and file searches to 10,000. Each limit is independently adjustable from 100 to 10,000. Scroll to load more results.
- The `.*`, `Aa`, `W` and `FN` buttons select regex, case sensitivity, whole words and whole filenames. Their shortcuts are `Cmd+R`, `Cmd+I`, `Cmd+B` and `Cmd+U`. Press `Cmd+?` for query syntax or open the regex reference from Help.
- The search field highlights query syntax, and the list highlights matching text. Press `Tab` to accept a suggestion from history or built-in keywords. Click the clock to reuse a query. History is shared across windows and can be disabled, cleared or limited to 0–5,000 entries (default 200).
- `Cmd+N` opens a separate window. `Cmd+T` opens a tab, `Cmd+W` closes it, and `Cmd+1…9` or `Ctrl+Tab` / `Ctrl+Shift+Tab` switches tabs. Drag tabs to reorder them or right-click to close other tabs or those to the right.

### Result actions

| Action | In the filename results list |
| --- | --- |
| Open and select | Use the arrow keys to move and Return or double-click to open. `Cmd+click` toggles individual items and `Shift+click` selects a range. The bottom bar shows the count and combined file size. |
| Locate and preview | `Cmd+double-click` reveals the item in Finder. In content results you can also use `Cmd+click`. Space toggles Quick Look, and `Option+P` toggles the in-window preview. |
| Copy and move | `Cmd+C` copies files and `Cmd+Shift+C` copies full paths. The context menu can copy filenames or open the containing folder in Finder or Terminal. Drag a file to another app. |
| Rename and trash | `F2` renames a single item. `Cmd+Delete` moves selected files to the Trash. In search-as-you-type mode, Return in the search field can also rename the selected file. |
| Arrange columns | Sort by relevance, name, extension, path, size or modification date. Right-click a header to choose columns, including created date, accessed date and file type. Drag headers to reorder or dividers to resize. Double-click a divider to fit. |

**Appearance** controls the accent color, result density and zoom. Use `Cmd++` / `Cmd+-` to zoom and `Cmd+0` to reset.

### Search inside files

1. The content index starts enabled with an **empty extension list**. In **Settings → Index File Info → Content Settings**, add extensions such as `md` or `cpp` and click **Apply**.
2. In **Settings → Search Text Content**, choose the maximum file size (default 1 MB). Follow the main index's folders and exclusions, or narrow the scope within indexed local files. This pane can also rebuild or clear the content index.
3. Choose **This Mac** or **All databases**, then type `infile:TODO`. The entire text after `infile:` is the literal phrase to find. Results can display the matching passage. Toggle snippets in **Search & Results**.

A keyword needs at least three UTF-8 bytes. If autocomplete suggests `content:`, type `infile:` to search file contents. The app shows up to 200 content hits or your configured result limit, whichever is lower. External volumes support filename and path searches.

Here `infile:Quick Look` finds the phrase in three source files and highlights the matching line in each snippet.

<p align="center"><a href="assets/screenshots/content-search.png"><img src="assets/screenshots/content-search.png" width="880" alt="Full-text search for Quick Look with three matching Swift files and highlighted excerpts"></a></p>

## Search cheat sheet

| Find or do this | Query |
| --- | --- |
| Name or path fragment | `readme` |
| Both fragments | `project pdf` |
| PDF files | `*.pdf` |
| Several source extensions | `ext:swift;h;cpp` |
| Files larger than 1 MB | `size:>1mb` |
| Files between 100 KB and 5 MB | `size:100kb..5mb` |
| Documents modified today | `dm:today doc:` |
| Swift files modified in the past seven days | `dm:last7days ext:swift` |
| Folders matching “backup” | `type:folder backup` |
| Include one path fragment and exclude another | `config path:Projects nopath:node_modules` |
| Direct children of directories matching the segments `local/bin` | `/local/bin/*` |
| Items directly inside a specific folder | `parent:/usr/local` |
| A phrase with spaces | `"meeting notes"` |
| Reports or invoices, excluding drafts | `<report \| invoice> !draft` |
| A case-sensitive whole filename | `case:wfn:"Makefile"` |
| Python files matching a regex | `regex:"^test_.*" ext:py` |
| Sort PDFs by size and display the path and size columns | `ext:pdf sort:size columns:path;size` |
| A literal phrase in indexed local text files | `infile:meeting notes` |

Date filters accept calendar dates and ranges. Use `dc:` for creation time and `da:` for access time. Other filters include `depth:`, `len:` (filename length in UTF-8 bytes), `ww:` (whole word), `nocase:` and size presets such as `size:large`. A leading `~/` expands to your home directory. Accented and other non-ASCII input supports NFC/NFD normalization. Use wildcards such as `report?.txt` for `report1.txt` and `reportA.txt`. Regex uses RE2. Quote the regex pattern to add further filters after it.

Built-in type macros include `audio:`, `video:`, `pic:`, `doc:`, `exe:` and `zip:`. To make a shortcut for your own file types, open **Settings → Search Macros**, name it `mycode` and set its expansion to `ext:swift;py;go`. Then type `mycode: report` to look for “report” in those types. [Query details](docs/architecture-current.md#查询行为)

## Local HTTP API and MCP

The desktop app serves HTTP on `127.0.0.1:19860` by default. In **Settings → General → HTTP API**, you can switch it off or change the port (1024–65535).

```sh
curl 'http://127.0.0.1:19860/api/search?q=readme&limit=10'
curl 'http://127.0.0.1:19860/api/search/content?q=TODO'
```

| Endpoint | Purpose |
| --- | --- |
| `GET /api/search` | Search names and paths with `q`. |
| `GET /api/search/content` | Search indexed local file text with `q`. |
| `GET /api/recent` | List recently modified items. |
| `GET /api/databases` | List databases, IDs and connection state. |
| `GET /api/status` | Read index and synchronization status. |
| `GET /api/health` | Check the service. |
| `GET /api/memory` | Inspect local index memory use. |
| `GET /api/content/config` | Read content extensions and the file size limit. |
| `POST /api/content/config` | Update content indexing settings. |
| `POST /api/index/rebuild` | Request a file index rebuild. |
| `POST /api/content/rebuild` | Request a content index rebuild. |

Both searches and recent records accept `limit` (default 100, maximum 10,000). For file searches or recent records, use `database=<id>` to select one database. File results include `databaseID`, `databaseName` and `online`. [HTTP request and response details](docs/architecture-current.md#http-接口与错误)

**MCP.** Enable Claude Code, Cursor or Claude Desktop in the app's **MCP Integration** menu. The client starts `MacEverythingMCP` over stdio and it connects to the local HTTP service. Its four tools are `search_files`, `search_content`, `recent_files` and `index_status`. If you changed the HTTP port, set the same port in the client's `args`, for example `["--port", "19861"]`. Indexing runs on your Mac. The connected client determines how it processes the results.

## Performance

The startup benchmark used **20,000 files and 1,000 directories**, warm filesystem caches and three alternating runs per version of the engine. The times below are medians from Core startup through synchronization and completion of the search indexes.

| Scenario | Before optimization | After optimization |
| --- | ---: | ---: |
| Repairing an older cache | 1,790.834 ms | 330.463 ms |
| Restarting with unchanged files | 354.522 ms | 64.485 ms |

The benchmark measures background index work on this dataset. Time to open the app window, run the first full-disk scan or return an interactive query is a separate measurement. [Benchmark setup, raw samples and reproduction steps](benchmarks/bench_local_startup.md)

## Development and validation

Build on macOS 14+ with full Xcode 15+ and CMake. The release script can build pinned RE2 and Abseil dependencies from source. To reuse prebuilt compatible libraries, set `RE2_DEPENDENCY_ROOT`. Packaging checks the architecture and minimum system version of the app, MCP executable and bundled libraries.

```sh
git clone https://github.com/zihaveaDream/MacEverything.git
cd MacEverything
brew install cmake
scripts/build-release-dmgs.sh arm64
# Intel target: scripts/build-release-dmgs.sh x86_64
```

The script uses `xcodebuild` and `scripts/create-dmg.sh` and writes DMGs to `artifacts/`. For a pushed `v*` tag, GitHub Actions tests and builds each architecture before publishing both packages. It reads the matching `docs/releases/<tag>.md` when available.

To run the native developer checks, first prepare dependencies for your Mac's architecture.

```sh
brew install re2 abseil
scripts/prepare-re2-deps.sh third_party/re2
make test-fast       # Core fast suite, bridge, Swift, search interactions and resources
make test-slow       # Scan, filesystem events and end-to-end checks
make test-all        # Complete Core suite
make test-portable   # Portable checks, also supported on Linux
```

The standalone daemon serves the HTTP API without a search window. Its options include `--root` (default `/`), `--port`, `--cache-dir` and `--log-dir`.

```sh
make daemon
./maceverything-daemon --port 19861 --root "$HOME/Documents"
```

| Directory | Contents |
| --- | --- |
| `MacEverything/App/` · `MacEverything/Bridge/` | SwiftUI app and Objective-C++ bridge to the engine |
| `MacEverything/Core/` · `MacEverything/CLI/` | C++ search and indexing engine, daemon and MCP executable |
| `tests/` · `MacEverythingUITests/` | Core, Swift and UI regression tests |
| `scripts/` · `docs/` · `benchmarks/` | Build tools, architecture notes and reproducible benchmarks |

[Project guide](docs/project-guide.md) · [Current architecture](docs/architecture-current.md) · [Changelog](docs/changelog/README.md) · [License](LICENSE)

## Acknowledgements

- Thanks to the authors and contributors of [ying-zhang/MacEverything](https://github.com/ying-zhang/MacEverything) for the search engine, interface and integrations this project builds on.
- Thanks to [Everything](https://www.voidtools.com/) for inspiring the search interface and query syntax.
- Thanks to the [LINUX DO](https://linux.do/) community for testing and feedback.
