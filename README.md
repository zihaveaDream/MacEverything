<p align="center">
  <img src="MacEverything/Assets.xcassets/AppIcon.appiconset/icon_256.png" alt="MacEverything" width="112" />
</p>

<h1 align="center">MacEverything</h1>
<p align="center"><b>记得一点文件名，就能找回那个文件。</b><br/>为 macOS 打造的原生文件搜索工具：文件名、路径、中文首字母，以及拔掉硬盘后仍可查询的文件索引。</p>
<p align="center"><b>中文</b> · <a href="README_EN.md">English</a></p>
<p align="center"><a href="https://github.com/zihaveaDream/MacEverything/releases">下载体验</a> · <a href="#本次二次开发的增强">功能增强</a> · <a href="#搜索速查">搜索速查</a> · <a href="#设置索引范围">索引设置</a> · <a href="#搜文件内容">全文搜索</a> · <a href="#开发与验证">开发文档</a></p>
<p align="center">
  <img src="https://img.shields.io/badge/macOS-14%2B-blue?logo=apple" alt="macOS 14+" />
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-green" alt="MIT License" /></a>
  <img src="https://img.shields.io/badge/interface-中文%20%2F%20English-orange" alt="中英文界面" />
  <img src="https://img.shields.io/badge/MCP-compatible-blueviolet" alt="MCP Compatible" />
</p>

找下载过的文档、定位项目源码、确认备份在哪块硬盘上——不用记住完整目录，也不用逐层翻 Finder。按下 **`Option+Space`**，输入片段，再用类型、路径、日期或大小缩小范围。

本项目基于 [ying-zhang/MacEverything](https://github.com/ying-zhang/MacEverything) 二次开发，在原有搜索引擎与查询能力上，持续完善多磁盘索引、启动同步和日常交互。下文描述**当前源码**；下载前请查看 Release 说明，安装包可能尚未包含全部增强。

## 先下载，试着找一个文件

**系统要求：macOS 14 或更新版本。**

1. 打开 [Releases](https://github.com/zihaveaDream/MacEverything/releases)，选择与你的 Mac 芯片对应的 DMG：Apple Silicon 使用 `arm64`，Intel 使用 `x86_64`。以实际发布附件为准；若没有对应安装包，可按下文从源码构建。
2. 打开 DMG，将 `MacEverything.app` 拖到「应用程序」，从应用程序目录启动。
3. 根据应用提示，在「系统设置 → 隐私与安全性 → 完全磁盘访问权限」中授权。首次扫描耗时取决于文件数量、索引范围和存储设备。
4. 按 `Option+Space` 唤出窗口，输入 `readme`、`*.pdf` 或一个中文文件名片段。

`Option+Space` 可显示或隐藏窗口，`Cmd+,` 打开全局快捷键设置。搜索框旁的齿轮和菜单栏图标都能打开完整设置。可在「通用」启用登录时启动或隐藏 Dock 图标，也可用 `open -a MacEverything --args --minimized` 在后台启动。授权后可点「重新检测」，若仍提示受限，彻底退出后重新打开。更新临时签名的构建后，可能需要重新添加当前应用副本。[权限检测说明](docs/changelog/153-permission-and-database-explanations.md)

## 本次二次开发的增强

| 增强 | 你能直接感受到的变化 |
| --- | --- |
| **外接硬盘独立索引** | 每个可识别的外接卷单独保存索引，可搜索全部数据库，也可只搜索本机或某个卷。同名卷按磁盘标识区分。 |
| **拔盘后继续找文件** | 未连接的硬盘保留文件名与路径，先查到文件在哪块盘，再连接打开。离线检索使用已保存记录，不代表文件当前可读取。 |
| **本机缓存优先启动** | 先把可查询的本机缓存交给界面，再后台加载外接库、追赶文件变更和构建加速索引，减少外接库拖慢启动的情况。 |
| **更高效的启动同步** | 合并历史事件中重复的目录重扫，批量写入启动变更，并缓存重复汉字的拼音首字母转换。 |
| **数据库管理** | 在「管理数据库」中清理已断开且当前没有同步任务的外接库。删除对象是保存的索引，磁盘上的文件会保留。 |
| **忽略安装镜像卷** | 挂载的 DMG、ISO 等临时镜像不再新建独立库；镜像文件本身仍可在本机索引中找到，旧镜像库可手动清理。 |
| **最近更改数量可配置** | 空查询可显示最近变动或空列表；最近记录上限支持 **100～10,000**，分批滚动加载，独立于搜索结果上限。 |
| **更顺手的结果操作** | 快捷类型筛选、路径筛选、多选、Quick Look、拖放、可调整结果列与视图缩放；文件操作失败会给出反馈。 |
| **输入与查询稳定性** | 改善中文输入法组字、过期查询取消、多窗口历史同步、分页删除与复杂过滤条件组合。 |
| **更清楚的状态说明** | 最近列表不再冒充搜索匹配数；数据库在线/离线状态和当前进程的权限检测都有对应说明。 |

这些增强建立在上游已有的文件搜索、全文索引、查询语法、HTTP API 和 MCP 能力之上。实现与回归记录见[多磁盘索引](docs/changelog/150-persistent-volume-indexes.md)、[缓存与同步优化](docs/changelog/156-instant-cache-sync-database-management.md)、[安装镜像处理](docs/changelog/157-ignore-disk-images-align-database-picker.md)。

## 看得见的功能

以下为 **v1.5.51 中文界面的真实窗口截图**，仅展示设置与内置帮助；没有使用本机私人文件列表，也没有合成搜索结果。英文界面跟随 macOS 首选语言切换。

### 搜索习惯，由你决定

在「设置 → 搜索与结果」可选择空查询显示最近更改或空列表，分别设置最近更改数量（默认 100）和文件搜索结果上限（默认 10,000，两者均可设为 100～10,000）。默认边输入边搜索，关闭后按回车提交。这里也可设置拼音首字母搜索、路径搜索加速和默认匹配方式。关闭路径加速可减少内存占用。

<p align="center"><img src="assets/screenshots/search-settings.jpg" alt="搜索与结果设置：最近更改数量、拼音首字母、路径加速、Enter 操作和搜索选项" width="760" /></p>

### 从一个词到一组条件

按 `Cmd+?` 打开搜索语法帮助，查看布尔运算、通配符、扩展名和大小条件。「帮助」菜单和搜索设置还提供独立的正则表达式参考。

<p align="center"><img src="assets/screenshots/query-help.jpg" alt="内置搜索语法帮助：AND、OR、NOT、Glob、正则、扩展名与大小过滤示例" width="650" /></p>

## 日常搜索，少走几步

- **文件名与路径一起搜**　普通词默认匹配文件名和完整路径，空格分隔的多个词按 AND 组合。记得目录片段和文件名片段就够了。
- **中文首字母**　开启后，可以用 `hyjy` 查找“会议纪要”等中文名称，也可以直接输入中英文片段。
- **输入与历史**　查询语法和结果中的命中部分会高亮。按 Tab 接受历史或关键词补全，点时钟按钮重用以前的查询。「搜索与结果」可关闭或清空历史，默认保留 200 条，上限可设为 0～5,000。
- **匹配方式**　搜索框旁的 `.*`、`Aa`、`W`、`FN` 分别切换正则、区分大小写、整词和完整文件名匹配。对应快捷键是 `Cmd+R`、`Cmd+I`、`Cmd+B`、`Cmd+U`。
- **缩小结果范围**　可按文件、文件夹、应用、文档、图片、代码、压缩包筛选，再按路径片段缩小范围。设置里可切换新查询无匹配时是否自动恢复「全部」。按 `Cmd+F` 在当前结果中查找，文件列表按名称筛选，全文列表按名称或命中片段筛选。
- **并行搜索**　`Cmd+N` 新建独立搜索窗口，`Cmd+T` 新建标签，`Cmd+W` 关闭当前标签。`Cmd+1…9` 选择标签，`Ctrl+Tab` / `Ctrl+Shift+Tab` 前后切换。标签可拖动排序，右键可关闭其他标签或右侧标签。

### 操作搜索结果

| 在文件名结果列表中 | 操作 |
| --- | --- |
| 选择和打开 | `↑` / `↓` 移动选中项，双击或在列表中按回车打开。`Cmd+单击` 逐项增减选择，`Shift+单击` 连选。底部显示选中项数和所选文件的合计大小。 |
| 查看位置或预览 | `Cmd+双击` 在 Finder 中定位（全文结果也支持 `Cmd+单击`）。Space 打开 Quick Look，`Option+P` 切换随选中项更新的窗口预览面板。 |
| 复制或拖出 | `Cmd+C` 复制选中的文件，`Cmd+Shift+C` 复制完整路径。右键还可复制名称，或在 Finder、终端中打开所在目录。可将文件拖到其他应用。 |
| 重命名或删除 | `F2` 重命名单个文件，`Cmd+Delete` 将选中项移入废纸篓。即时搜索时可将搜索框的回车操作设为重命名已选文件。 |

默认按相关度排序。点名称、扩展名、路径、大小或修改日期的列头可更改排序。右键列头选择可见列（包括创建日期、访问日期和文件类型），拖动列头重排名称以外的列，拖动分隔线调宽，双击分隔线自动适配。「外观」可调整强调色和行密度，`Cmd++` / `Cmd+-` 缩放视图，`Cmd+0` 还原。

## 搜索速查

| 想找什么 | 输入示例 |
| --- | --- |
| 文件名或路径包含某个片段 | `readme` |
| 同时包含两个片段 | `project pdf` |
| PDF 文件 | `*.pdf` |
| 多种源码扩展名 | `ext:swift;h;cpp` |
| 大于 1 MB 的文件 | `size:>1mb` |
| 100 KB 到 5 MB 的文件 | `size:100kb..5mb` |
| 今天修改的文档 | `dm:today doc:` |
| 近七天修改的 Swift 文件 | `dm:last7days ext:swift` |
| 文件夹 | `type:folder backup` |
| 限定或排除路径 | `config path:Projects nopath:node_modules` |
| 列出路径匹配 `local/bin` 的目录的直接子项 | `/local/bin/*` |
| 包含空格的精确短语 | `"meeting notes"` |
| 任意一个词，并排除草稿 | `<report \| invoice> !draft` |
| 区分大小写的完整文件名 | `case:wfn:"Makefile"` |
| 正则再叠加扩展名条件 | `regex:"^test_.*" ext:py` |
| 在图形界面按大小排列 PDF，并显示路径和大小 | `ext:pdf sort:size columns:path;size` |
| 在已建全文索引的本机文件中查找 TODO | `infile:TODO` |

常用条件还包括 `parent:`（直接父目录的完整路径）、`depth:`（目录深度）、`dc:`（创建日期）、`da:`（访问日期）、`len:`（文件名的 UTF-8 字节数）、`ww:`（整词）和 `nocase:`（忽略大小写）。日期支持具体日期和范围，大小支持 `size:large` 等预设。通配符 `*` 匹配任意长度，`?` 匹配一个字节，例如 `report?.txt` 可匹配 `report1.txt`。查询开头的 `~/` 会展开为用户主目录，非 ASCII 查询支持 NFC/NFD 归一化。

内置类型宏有 `audio:`、`video:`、`pic:`、`doc:`、`exe:` 和 `zip:`。在「设置 → 搜索宏」添加名称 `mycode`、展开内容 `ext:swift;py;go`，以后输入 `mycode: report` 就能在这些类型中查找 report。正则使用 RE2，需要在正则后附加条件时，把表达式放进双引号。[查询语义与示例](docs/architecture-current.md#查询行为)

## 设置索引范围

本机默认扫描应用程序目录以及存在的桌面、下载、文稿、图片、影片、音乐、公共文件夹和 iCloud 云盘。找不到放在其他目录的项目时，先将其加入「设置 → 索引范围」，再重建索引。

- **索引范围与排除**　可添加多个目录，选择是否索引隐藏项、系统文件和应用包内部，按文件夹或名称模式（如 `node_modules`、`*.tmp`）排除。范围和排除规则修改后，点「立即重建索引」或按 `Cmd+Shift+R`。索引范围页也可恢复默认配置。
- **刷新与维护**　可选择实时监控文件变动或手动刷新，在「通用」切换自动索引维护。搜索窗口的状态栏显示缓存加载、扫描、同步或实时监控状态，也能查看索引条数、内存占用和查询耗时。
- **索引文件信息**　可查看本机、外接卷与全文索引占用的磁盘空间及记录数，以及本机和全文索引的文件与写前日志（WAL）路径。

## 搜文件内容

1. 首次使用时，**全文索引开关默认开启，扩展名列表为空**。打开「设置 → 索引文件信息 → 内容设置」，添加需要的扩展名（如 `md`、`cpp`），点「应用」开始建索引。
2. 「设置 → 搜索文本内容」可调整单文件大小上限（默认 1 MB），沿用主索引的目录与排除规则，或在已索引的本机文件中缩小范围。这里也可以重建或清除全文索引。日常增量索引会跳过未变动的文件。
3. 选择「本机」或「全部数据库」，输入 `infile:TODO`。前缀后的整段文字都是搜索词，例如 `infile:meeting notes` 查找连续的 `meeting notes`。结果可显示命中片段和高亮。「搜索与结果」可切换片段显示。

如果搜索框补全提示 `content:`，请手动输入 `infile:` 进入全文模式。关键词至少需要 3 个 UTF-8 字节（一个常用汉字即可）。图形界面最多显示设置上限与 200 中的较小值。外接卷只提供文件名和路径检索。

## 外接硬盘：先找位置，再接硬盘

搜索页的数据库选择器可切换全部数据库、本机或单个卷。「管理数据库」显示卷标识、最近挂载位置、连接状态和条目数（含文件和文件夹）。各卷优先以 UUID 区分。拔出后仍可查找和复制已保存的名称与路径，重新连接时优先增量同步。要打开、预览或修改文件，请先连接原磁盘。

数据库保存在 `~/Library/Application Support/com.maceverything.app/`。清理不再需要的离线索引请使用「管理数据库」。挂载的安装镜像会被忽略；旧版本留下的镜像库不会自动删除。

## AI 与脚本也能调用

### MCP

内置 [Model Context Protocol](https://modelcontextprotocol.io/) 服务器，可通过应用菜单配置 Claude Code、Cursor、Claude Desktop 等客户端。

| 工具 | 用途 |
| --- | --- |
| `search_files` | 搜索文件名与路径 |
| `search_content` | 搜索已索引的本机文件内容 |
| `recent_files` | 获取最近修改记录 |
| `index_status` | 查看索引状态与统计 |

客户端通过 stdio 启动 `MacEverythingMCP`，由它访问运行中的本机 HTTP 服务。菜单生成的客户端配置使用默认端口。如果修改了 HTTP 端口，请在客户端配置的 `args` 中填入匹配的参数，例如 `["--port", "19861"]`。

### 本机 HTTP API

桌面应用默认在本机回环地址的 `19860` 端口提供 HTTP 服务。「设置 → 通用 → HTTP API」可关闭服务或修改端口（1024～65535）。以下示例使用默认端口。

```bash
curl 'http://localhost:19860/api/search?q=readme&limit=10'
curl 'http://localhost:19860/api/search/content?q=TODO'
curl 'http://localhost:19860/api/recent?limit=20'
curl 'http://localhost:19860/api/databases'
curl 'http://localhost:19860/api/status'
```

从 `/api/databases` 取得 ID 后，可用 `database=<id>` 限定文件搜索与最近记录。文件结果含 `databaseID`、`databaseName`、`online`。两个搜索接口和最近记录均支持 `limit`（默认 100，最高 10,000）。

| 服务与索引管理 | 接口 |
| --- | --- |
| 检查服务、查看本机索引内存用量 | `GET /api/health`、`GET /api/memory` |
| 读取或更新全文索引的扩展名和大小上限 | `GET /api/content/config`、`POST /api/content/config` |
| 重建文件索引或全文索引 | `POST /api/index/rebuild`、`POST /api/content/rebuild` |

索引与搜索在本机运行，AI 客户端如何处理返回数据取决于客户端。[完整 HTTP 参数与返回值](docs/architecture-current.md#http-接口与错误)

## 性能：有依据，也有边界

搜索引擎使用名称/路径 Trigram 倒排索引、扩展名索引、SoA 数据布局与 SIMD；文件变更由 FSEvents 追踪，快照与 WAL 保留索引。启动先提供缓存，再后台同步。实际速度受文件数量、查询条件、权限、磁盘和缓存状态影响。

[2026-09-08 启动对照实验](benchmarks/bench_local_startup.md)使用独立的 **20,000 文件、1,000 目录**语料，优化前后各交替运行三次：

| 指标（三次中位数） | 优化前 | 优化后 |
| --- | ---: | ---: |
| 旧缓存修复：同步与加速索引全部完成 | 1,790.834 ms | 330.463 ms |
| 无变化重启：同步与加速索引全部完成 | 354.522 ms | 64.485 ms |

这是热文件缓存下的 Core 工作区对照，不包含窗口创建，不是上游版本对比，也不能外推整盘扫描时间。复现步骤、全部样本与正确性检查均在基准文档中。更多历史数据见[搜索基准](docs/benchmark/README.md)与[字符串搜索报告](docs/string_search_benchmark_report.md)。

## 开发与验证

**要求：** macOS 14+、完整 Xcode 15+；构建需要 RE2 与 Abseil。已有匹配架构的 `third_party/re2` 时，发布脚本会优先使用，否则从 Homebrew 准备依赖。

```bash
git clone https://github.com/zihaveaDream/MacEverything.git
cd MacEverything
brew install re2 abseil

# 本地 xcodebuild + 依赖嵌入/架构校验 + scripts/create-dmg.sh
scripts/build-release-dmgs.sh arm64
# Intel Mac 使用：scripts/build-release-dmgs.sh x86_64
```

生成的安装包位于 `artifacts/`。发布脚本为对应架构嵌入 RE2 及依赖，下载用户无需单独安装 Homebrew。手动构建和打包：

```bash
xcodebuild -project MacEverything.xcodeproj -scheme MacEverything \
  -configuration Release build SYMROOT=build
mkdir -p artifacts
scripts/create-dmg.sh build/Release/MacEverything.app artifacts/MacEverything-local.dmg
```

无界面 CLI 守护进程可独立提供检索与 HTTP 服务。`--root` 指定扫描目录（默认 `/`），`--port` 指定监听端口，`--cache-dir` 和 `--log-dir` 指定缓存与日志目录。下例用单独端口，与桌面应用的默认端口错开。

```bash
make daemon
./maceverything-daemon --port 19861 --root "$HOME/Documents"
```

验证入口：

```bash
make test-fast       # 原生快速回归、桥接检查、Swift 与资源检查
make test-slow       # 较慢的扫描、事件及端到端检查
make test-all        # 全部核心测试
make test-portable   # 可移植逻辑检查（也支持 Linux）
```

核心测试覆盖查询、内容搜索、持久化恢复、多卷隔离、离线重启、事件同步与取消；Swift 检查覆盖输入、历史、分页和权限探测。真实 FSEvents、实体磁盘与 GUI 仍需 macOS 验收。

| 目录 | 内容 |
| --- | --- |
| `MacEverything/App/` | SwiftUI 界面、设置、窗口与文件操作 |
| `MacEverything/Bridge/` | Objective-C++ 桥接 |
| `MacEverything/Core/` | C++20 搜索、扫描、索引与持久化 |
| `MacEverything/CLI/` | 守护进程与 MCP |
| `tests/`、`MacEverythingUITests/` | 回归与界面测试 |
| `scripts/` | 构建、打包与检查 |
| `docs/`、`benchmarks/` | 架构、变更与可复现实验 |

进一步阅读：[项目指南](docs/project-guide.md) · [当前架构](docs/architecture-current.md) · [变更记录](docs/changelog/README.md) · [验证与验收](docs/optimization/validation.md)。欢迎提交 Issue 或 Pull Request；反馈时请附应用版本、macOS 版本、芯片类型、可复现步骤，并移除私人路径与文件内容。

## 许可证

基于 [MIT License](LICENSE) 开源。如果它帮你找文件更轻松，欢迎给项目一颗 Star，也欢迎分享使用反馈。

## 🙏 致谢

感谢 [ying-zhang/MacEverything](https://github.com/ying-zhang/MacEverything) 提供二次开发的基础，感谢上游项目与所有贡献者在搜索引擎、界面和工具集成上的工作。

感谢 [Everything](https://www.voidtools.com/) 带来的文件搜索体验与查询语法灵感。

感谢 [linuxdo](https://linux.do/) 社区的交流、分享与反馈，让项目的迭代更高效。
