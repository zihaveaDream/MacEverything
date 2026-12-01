<div align="center">

<img src="MacEverything/Assets.xcassets/AppIcon.appiconset/icon_256.png" alt="MacEverything 应用图标" width="88" height="88">

# MacEverything

**在 Mac 上按文件名、路径或中文首字母找文件。备份盘拔了，也能查出文件在哪块盘上。**

简体中文 · [English](README_EN.md)

[![版本 1.5.52](https://img.shields.io/badge/version-v1.5.52-186658?style=flat-square)](docs/releases/v1.5.52.md)
[![macOS 14+](https://img.shields.io/badge/macOS-14%2B-30343B?style=flat-square&logo=apple)](#安装)
[![MIT](https://img.shields.io/badge/License-MIT-46759B?style=flat-square)](LICENSE)

[下载 Apple Silicon 版](https://github.com/zihaveaDream/MacEverything/releases/download/v1.5.52/MacEverything-arm64.dmg) · [下载 Intel 版](https://github.com/zihaveaDream/MacEverything/releases/download/v1.5.52/MacEverything-x86_64.dmg)

[核心特点](#核心特点) · [界面截图](#界面截图) · [功能清单](#功能清单) · [搜索速查](#搜索速查) · [脚本与-ai-工具](#脚本与-ai-工具) · [开发与验证](#开发与验证) · [致谢](#致谢)

</div>

## 核心特点

- **硬盘离线也能查。** 本机和每个可识别的外接卷各有一份索引。搜索结果带有来源磁盘，即使两块备份盘同名，也能确定要接哪一块。重新接上后，应用会核对磁盘身份并追踪变化。
- **打开窗口就能用已有缓存。** 启动时优先恢复本机索引，外接库和搜索加速索引随后在后台加载。v1.5.52 改进了大索引的变更日志恢复，并在状态栏区分「正在恢复已保存的索引」和实际扫描。
- **一个窗口保留多组搜索。** 可以在一个标签查项目源码，在另一个标签搜文档正文。切换标签时，查询词、标题、选中项和列表跟随当前标签。快速输入时，应用会取消旧查询。
- **从结果直接处理文件。** 按路径或类型缩小结果，再用 `Cmd+F` 二次查找。可以并排预览、多选复制、定位 Finder，也能按工作习惯排列结果列，重启后保留布局。

## 界面截图

以下为 v1.5.52 的中文界面。演示索引只收录复制到临时目录的项目源码和说明文件。设置窗口使用独立的默认配置。

### 文件名搜索

输入 `search ext:swift`，在 206 条演示记录中找到 9 个匹配项。点击图片可查看原尺寸。

<p align="center"><a href="assets/screenshots/search-window.png"><img src="assets/screenshots/search-window.png" alt="文件名搜索命中 SearchInput.swift、SearchOptions.swift 等 9 项，列表显示路径、扩展名和大小" width="880"></a></p>

### 搜索设置与语法帮助

| 搜索与结果 · 最近更改上限、回车动作、匹配方式 | 语法帮助 · 布尔运算、通配符、RE2 正则 |
| :---: | :---: |
| [<img src="assets/screenshots/search-options.png" alt="搜索与结果设置" width="430">](assets/screenshots/search-options.png) | [<img src="assets/screenshots/syntax-guide.png" alt="内置搜索语法帮助" width="430">](assets/screenshots/syntax-guide.png) |

## 安装

1. 在「关于本机」查看芯片，Apple Silicon 选择 `arm64`，Intel 选择 `x86_64`。两个版本均支持 macOS 14 及以上。[全部发行版本](https://github.com/zihaveaDream/MacEverything/releases)
2. 打开 DMG，将应用拖入「应用程序」并从那里启动。要索引受保护目录，请在「系统设置 → 隐私与安全性 → 完全磁盘访问权限」中授权，再回到应用点「重新检测」。若更新后仍提示受限，退出并重新打开，必要时重新添加当前应用。[权限检测说明](docs/changelog/153-permission-and-database-explanations.md)
3. 按 **`Option+Space`** 唤出窗口，输入文件名片段或 `*.pdf`。若项目在自定义目录，打开搜索框旁的齿轮，在「索引范围」中添加目录并重建索引。首次扫描完成后，同一范围内的后续变更可以增量更新。

## 功能清单

### 磁盘与索引

| 场景 | 使用方式与行为 |
| --- | --- |
| 同时找本机和备份盘 | 数据库选择器可选「全部数据库」「本机」或某个卷。离线记录保留名称、路径、大小和修改时间，可复制名称与路径。打开、预览或修改文件时需要接回原盘。 |
| 管理外接库 | 「管理数据库」显示条目数、卷标识、最近挂载位置和连接状态。同一卷改名或换挂载位置后可更新路径。断开且未在同步的库可手动清理，磁盘文件会保留。挂载 DMG、ISO 等安装镜像时会跳过临时卷。 |
| 迁移旧索引 | 索引保存在 `~/Library/Application Support/com.maceverything.app/`。升级时先备份旧库，缺少卷身份的旧记录保留为离线的「历史索引」。[磁盘索引与迁移](docs/changelog/150-persistent-volume-indexes.md) |
| 选择扫描范围 | 默认涵盖应用程序和存在的常用用户目录、公共文件夹、iCloud 云盘。可另加目录、只索引某个外接盘子目录，选择是否扫描隐藏项、系统文件和应用包内部，按目录或名称模式排除 `node_modules`、`*.tmp` 等。修改范围或排除后按 `Cmd+Shift+R` 重建。 |
| 追赶文件变化 | 支持实时监控、手动刷新和自动索引维护。后台按 FSEvents 日志增量同步，合并重复的目录重扫、批量写入变更并复用汉字首字母。磁盘中断、权限不足或重扫不完整时保留已知记录，后续重试。 |
| 查看索引状态 | 状态栏显示缓存恢复、扫描或同步进度、条目数、内存用量与查询耗时。「索引文件信息」列出本机、外接库及全文索引的磁盘占用。 |

### 搜索与多任务

| 功能 | 怎么用 |
| --- | --- |
| 输入与匹配 | 文件名和完整路径均可匹配。开启拼音首字母后可用 `hyjy` 找「会议纪要」。中文输入法组字时回车确认输入。输入框会高亮语法，Tab 接受历史或关键词建议。可关闭路径加速以节省内存。 |
| 匹配选项与宏 | `.*`、`Aa`、`W`、`FN` 分别切换正则、区分大小写、整词和完整文件名，对应 `Cmd+R/I/B/U`。在「搜索宏」把 `mycode` 定义为 `ext:swift;py;go`，以后用 `mycode: report` 即可查这几类文件。 |
| 最近更改与历史 | 空查询可显示最近更改或空列表。最近更改默认 100 条，文件搜索默认最多 10,000 条，两者独立可调（100～10,000）。滚动可继续加载，底栏会区分最近记录数和搜索匹配数。时钟按钮可重用跨窗口的查询历史，历史可关闭、清空或设上限（默认 200，最多 5,000）。 |
| 标签与窗口 | `Cmd+T/W` 新建或关闭标签，`Cmd+1…9` 直达标签，`Ctrl+Tab` / `Ctrl+Shift+Tab` 前后切换。标签可拖动排序，右键可关闭其他标签或右侧标签。`Cmd+N` 另开搜索窗口。 |
| 缩小结果范围 | 快捷筛选支持文件、文件夹、应用、文档、图片、代码、压缩包，可叠加路径片段。可设置新查询无匹配时自动恢复「全部」。`Cmd+F` 在文件列表中筛名称，在全文列表中筛名称或命中片段。 |
| 唤出与输入习惯 | `Option+Space` 显示或隐藏窗口，`Cmd+,` 修改全局快捷键。可登录启动、隐藏 Dock 图标、从菜单栏唤出，或以 `--minimized` 后台启动。支持边输入边搜，也可关闭后用回车提交。界面跟随 macOS 的中英文偏好。 |

### 结果操作

| 操作 | 鼠标或快捷键 |
| --- | --- |
| 选中与打开 | 方向键移动，双击或在列表中按回车打开。`Cmd+单击` 增减选中项，`Shift+单击` 连选。底栏显示选中项的信息，多选时汇总数量和文件大小。 |
| 定位与预览 | 文件名列表中 `Cmd+双击` 在 Finder 中定位，全文列表也支持 `Cmd+单击` 定位。Space 打开 Quick Look，`Option+P` 切换随选中项更新的窗口内预览面板。 |
| 文件操作 | `Cmd+C` 复制文件，`Cmd+Shift+C` 复制完整路径，右键可复制名称或在 Finder、终端中打开所在目录。支持拖出文件、`F2` 重命名和 `Cmd+Delete` 移入废纸篓。即时搜索时可将搜索框的回车设为重命名已选文件。 |
| 列与布局 | 默认按相关度排序，可按名称、扩展名、路径、大小或修改日期排序。右键列头可增减列，包括创建日期、访问日期和类型。拖动列头重排，拖动边界调宽，双击边界自动适宽，宽表可横向滚动。可调整行密度和强调色，用 `Cmd++`、`Cmd+-` 缩放，`Cmd+0` 还原。 |

### 搜文件内容

1. 打开「设置 → 索引文件信息 → 内容设置」，添加 `md`、`cpp` 等需要的扩展名并点「应用」。**新安装时全文开关已开启，扩展名列表为空。**
2. 在「搜索文本内容」设置单文件大小上限（默认 1 MB）。可沿用主索引的目录和排除规则，或在已索引的本机文件中缩小范围。这里也可以重建或清除全文索引。
3. 选「本机」或「全部数据库」，输入 `infile:meeting notes`。前缀后的整段文字都是要查找的原文。结果显示文件路径和高亮片段。关键词至少需要 3 个 UTF-8 字节，界面最多显示设置上限与 200 中的较小值。外接卷提供文件名和路径检索。

下图的三个文件都在正文中提到 `Quick Look`。如补全提示 `content:`，请手动输入 `infile:` 进入全文模式。

<p align="center"><a href="assets/screenshots/content-search.png"><img src="assets/screenshots/content-search.png" alt="infile:Quick Look 命中三个 Swift 文件，结果高亮显示正文中的匹配短语" width="880"></a></p>

## 搜索速查

| 要找的东西 | 输入 |
| --- | --- |
| 名称或路径中包含片段，同时满足多个词 | `readme` · `project pdf` |
| 通配符与连续短语 | `*.pdf` · `"meeting notes"` |
| 多种扩展名 | `ext:swift;h;cpp` |
| 大于 1 MB，或介于 100 KB 和 5 MB 之间 | `size:>1mb` · `size:100kb..5mb` |
| 今天修改的文档，或近七天修改的 Swift 文件 | `dm:today doc:` · `dm:last7days ext:swift` |
| 名称匹配的文件夹，或指定目录的直接子项 | `type:folder backup` · `/local/bin/*` |
| 包含项目路径并排除依赖目录 | `config path:Projects nopath:node_modules` |
| 二选一并排除草稿 | `<report \| invoice> !draft` |
| 大小写完全一致的文件名 | `case:wfn:"Makefile"` |
| 正则后叠加扩展名 | `regex:"^test_.*" ext:py` |
| 用查询调整界面中的排序和列 | `ext:pdf sort:size columns:path;size` |
| 查找已索引文本中的 TODO | `infile:TODO` |

还可用 `parent:` 限定直接父目录、`depth:` 限定目录深度、`len:` 限定文件名 UTF-8 字节数，或用 `dc:`、`da:` 按创建或访问日期过滤。`~/` 可以在查询开头展开。内置类型宏包括 `audio:`、`video:`、`pic:`、`doc:`、`exe:`、`zip:`。按 `Cmd+?` 可打开语法帮助，「帮助」菜单还有单独的正则参考。[查询行为与边界](docs/architecture-current.md#查询行为)

## 脚本与 AI 工具

### 本机 HTTP API

桌面应用默认监听 `127.0.0.1:19860`，开关与端口在「设置 → 通用 → HTTP API」。先获取磁盘 ID，再把 `database=<id>` 加到文件搜索或最近更改查询。结果中的 `databaseID`、`databaseName`、`online` 标明来源与连接状态。

```bash
curl 'http://127.0.0.1:19860/api/databases'
curl 'http://127.0.0.1:19860/api/search?database=local&q=readme&limit=10'
curl 'http://127.0.0.1:19860/api/search/content?q=TODO&limit=10'
```

| 用途 | 接口 |
| --- | --- |
| 文件搜索、全文搜索、最近更改 | `GET /api/search` · `GET /api/search/content` · `GET /api/recent` |
| 列出数据库、索引状态、服务健康与内存占用 | `GET /api/databases` · `GET /api/status` · `GET /api/health` · `GET /api/memory` |
| 读写全文配置、请求重建 | `GET /api/content/config` · `POST /api/content/config` · `POST /api/index/rebuild` · `POST /api/content/rebuild` |

三个列表接口的 `limit` 默认 100，上限 10,000。[HTTP 参数与返回值](docs/architecture-current.md#http-接口与错误)

### MCP

打开「MCP 集成」可为 Claude Code、Cursor 或 Claude Desktop 配置本应用。客户端通过 stdio 启动 `MacEverythingMCP`，它从本机 HTTP 服务取数。四个只读工具分别是文件搜索 `search_files`、全文搜索 `search_content`、最近记录 `recent_files` 和索引状态 `index_status`。自定义 HTTP 端口时，在客户端的 `args` 中设置相同端口，例如 `["--port", "19861"]`。

## 启动性能

在 20,000 个文件、1,000 个目录的固定语料上，交替运行优化前后版本各三次。下表为热文件缓存下，核心引擎完成同步和索引加速准备的中位数。窗口创建和首次全盘扫描使用不同的计时范围。[启动基准与复现步骤](benchmarks/bench_local_startup.md)

| 场景 | 优化前 | 优化后 |
| --- | ---: | ---: |
| 修复旧缓存并完成同步 | 1,790.834 ms | 330.463 ms |
| 文件无变化时重启 | 354.522 ms | 64.485 ms |

## 开发与验证

使用 macOS 14+ 和完整 Xcode 15+。发布脚本调用 `xcodebuild` 和 `scripts/create-dmg.sh`，验证应用、MCP 和嵌入库的架构、最低系统版本及签名，将 DMG 写入 `artifacts/`。它可复用兼容的 RE2/Abseil 目录（`RE2_DEPENDENCY_ROOT`），也可用 CMake 构建固定版本的依赖。

```bash
git clone https://github.com/zihaveaDream/MacEverything.git
cd MacEverything
brew install cmake
scripts/build-release-dmgs.sh arm64 x86_64
```

```bash
# 开发和测试使用当前 Mac 架构的依赖
brew install re2 abseil
scripts/prepare-re2-deps.sh third_party/re2
make test-fast
make daemon
./maceverything-daemon --port 19861 --root "$HOME/Documents"
```

守护进程也可用 `--cache-dir`、`--log-dir` 指定缓存与日志目录。慢速原生回归用 `make test-slow`，全部核心测试用 `make test-all`，Linux 可移植检查用 `make test-portable`。

| 目录 | 内容 |
| --- | --- |
| `MacEverything/App/` · `MacEverything/Bridge/` | SwiftUI 界面、连接搜索引擎的 Objective-C++ 桥接层 |
| `MacEverything/Core/` · `MacEverything/CLI/` | 索引引擎、守护进程与 MCP |
| `tests/` · `MacEverythingUITests/` · `scripts/` | 核心与界面回归、构建、签名和打包 |
| `docs/` · `benchmarks/` | [项目指南](docs/project-guide.md)、[变更记录](docs/changelog/README.md)、[发布说明](docs/releases/v1.5.52.md)和可复现实验 |

本项目遵循 [MIT 许可证](LICENSE)。

## 致谢

- 感谢 [ying-zhang/MacEverything](https://github.com/ying-zhang/MacEverything) 的作者及贡献者，为本项目的搜索引擎、界面和工具集成奠定基础。
- 感谢 [Everything](https://www.voidtools.com/) 带来的文件检索与查询语法灵感。
- 感谢 [LINUX DO](https://linux.do/) 社区的测试与反馈。
