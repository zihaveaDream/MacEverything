# MacEverything 当前项目文档

更新日期：2026-09-05。本文描述当前工作区，包含尚未发布的多磁盘索引和本轮优化。版本发行说明与历史性能记录不能替代当前构建验证。

23:13 追加打包已完成：arm64 Release 原生构建、1651 项原生快速检查、应用签名与 DMG 完整性核验通过；安装包位于 `artifacts/MacEverything-1.5.45-optimized-arm64-20260905-231315.dmg`。界面和实体磁盘手工验收仍待执行。

## 产品定位与功能

MacEverything 是 macOS 原生文件搜索工具。文件名搜索由自己的索引提供，不依赖 Spotlight 查询。核心能力包括文件名和路径检索、通配符、正则、日期/大小/类型筛选、中文首字母、最近文件、多窗口、离线磁盘索引及可选全文搜索。

界面支持快捷筛选、路径筛选、结果内查找、排序、分页、文件多选、Quick Look 和文件操作。HTTP API 与 MCP 面向本机程序和工具使用。

## 架构与数据流

| 层 | 主要实现 | 责任 |
| --- | --- | --- |
| 应用生命周期 | MacEverythingApp、AppDelegate | 窗口、菜单、快捷键、退出 |
| 服务状态 | SearchServiceModel | 启动、索引进度、磁盘列表、刷新节流 |
| 窗口搜索状态 | SearchViewModel | 每窗口会话、取消、防抖、选择、分页 |
| 可移植输入逻辑 | SearchInput、ResultPageCursor、SearchHistoryStore | 查询组合、路径边界、游标与历史 |
| 平台交互 | ContentView、ResultRow、ContentResultRow、FileActions | 展示、键盘、预览与操作反馈 |
| 桥接 | MacSearchBridge 及 Content 分类 | Swift/C++ 转换、服务快照、配置与回调 |
| 搜索核心 | SearchEngine、QueryParser、ContentIndex、ContentSearch | AST、倒排索引、验证与排序 |
| 持久化与扫描 | ServiceEngine、IndexPersistence、VolumeIndexManager | 数据库生命周期、WAL、扫描、FSEvents |

文件查询流程：输入归一化 → 搜索选项/宏/快捷筛选组合 → 防抖 → 桥接 → 数据库选择 → 核心候选与匹配 → Swift 值类型结果 → 排序和分页。

每次重新输入都会取消旧的 Swift 任务和引擎会话，并更新结果代次。回调必须确认代次仍有效。搜索中显示明确状态；关闭“边输入边搜索”时显示回车提示，防止在新输入下打开旧结果。

全文查询流程：trigram 候选 ID → 文件元数据与范围过滤 → 每批最多 32 个文件验证/生成片段 → 仅保留真实命中 → 应用结果上限。GUI 与 HTTP 使用同一实现。每批之间及读取前检查会话取消，已开始的单次文件读取不强行中断。

## 数据库与磁盘

当前存储根目录为 `~/Library/Application Support/com.maceverything.app/`：

```text
local/                    本机文件和内容索引
volumes/catalog.plist     磁盘身份、路径和同步进度
volumes/<磁盘 ID>/         各卷独立快照与 WAL
legacy-backup/            旧聚合索引迁移备份
```

本机库和外接卷分别保存。磁盘身份使用 UUID，不用卷名代替。离线卷保留已知文件元数据；用户打开、预览、重命名或删除文件之前核对卷可用性。扫描失败或磁盘断开时保留旧记录，待重新连接重试。

文件快照采用 v6 flat/SoA 数据，增量修改记录在 WAL 中；旧版分页持久化路径仍服务于兼容与恢复。内容索引默认关闭，单独配置可索引扩展名、大小与范围。全文检索目前使用本机内容索引，GUI 排除外接卷路径。

## 查询行为

| 目的 | 示例 |
| --- | --- |
| 多扩展名 | `ext:swift;h;cpp` |
| 大小范围 | `size:100kb..5mb` |
| 合并条件 | `<alpha | beta> type:file` |
| 带空格路径 | `path:"/My Documents" ext:txt` |
| 指定父目录 | `parent:/Users/me/src` |
| 严格日期 | `dm:2024-02-29`、`dm:>=today` |
| 正则与其他条件 | `regex:"alpha|beta" ext:txt` |
| 区分大小写的正则 | `case:regex:"^Report"` |
| 多词统一区分大小写 | `case:<Alpha Beta ext:txt>` |
| 整词匹配并过滤扩展名 | `ww:<Report ext:txt>` |
| 完整文件名 | `case:wfn:"My Report.txt"` |
| 全文内容 | `infile:needle` |

未加引号的 `regex:` 保留“其后全部文本都是表达式”的行为。需要同时添加后续条件时给正则参数加引号。引号内支持 `\"` 和 `\\`。

无效数字、溢出大小、非法日期、倒置范围匹配不到结果，不抛出解析异常。解析最多接受 64 KiB 输入、128 层分组；相对日期数量限制为 1–10000。日期范围按本地日历计算，因此夏令时切换日不一定是 24 小时。

搜索宏只在完整 token 边界展开一次，不替换路径、引号内文字或正则正文。快捷筛选作用于整个 OR 表达式。界面的大小写与整词/完整文件名选项通过分组作用于全部匹配词，保留 `ext:`、`size:` 等元数据过滤条件；含空格的完整文件名使用引号。正则开关把整个输入作为表达式。分组整词选项保留组内显式正则的匹配方式，分组大小写选项统一设置组内匹配词的大小写行为。

全文候选依赖至少三个 UTF-8 字节的关键词；这不是三个中文字符。GUI 最多显示 `min(设置上限, 200)` 个全文命中。达到上限时提示缩小范围，不推断尚未统计的总命中数。

## 并发与性能约束

- 服务和数据库使用快照/共享所有权保护异步访问；每窗口独立查询会话，互不取消。
- 已结束查询不再由会话注册表永久持有；过期 ID 分批清理。
- 文件名检索结合名称/路径 trigram、扩展名索引、SoA 和 SIMD。实际耗时依赖数据、查询选择性和存储设备。
- 删除结果后将分页游标重新对齐可见前缀；加载下一页在 MainActor 同步切片，避免过期下标。
- Swift 不再保留从桥接转换后无用途的 Objective-C 结果缓存。
- 普通文件使用按类型缓存的图标，避免渲染列表时为每种文件调用磁盘图标查询。应用包仍使用其专有图标。
- HTTP 最多保留 32 个活动连接工作线程，及时回收结束的线程；请求头限制 16 KiB，正文限制 64 KiB，接收总期限 5 秒，发送设置超时。

## HTTP 接口与错误

常用接口：`/api/search`、`/api/search/content`、`/api/recent`、`/api/status`、`/api/databases`、`/api/health`。文件查询接受 `database` 选择库。管理接口沿用现有路径和成功状态码，重建请求返回 202。

服务器必须读完请求头和声明的正文再执行路由。拒绝重复/非法 Content-Length 和当前不支持的 Transfer-Encoding。错误响应包括 400（格式错误）、408（不完整/超时）、413（正文过大）、431（请求头过大）。`start(0)` 可分配临时端口供隔离测试。

## 开发、验证与交付

命令入口与 Git 操作保留在 Orb Ubuntu。首轮使用 Linux 编译器做回归与 macOS 目标源码检查；用户追加生成 DMG 后，通过 OrbStack `mac` 调用宿主 Xcode 与打包工具，完成原生构建。应用目标依旧是 macOS。

```sh
# 在 Orb Ubuntu 中运行可移植测试
orb -m ubuntu bash -lc 'cd /Users/r3d/Documents/myProject/MacEverything && SWIFT_TOOLCHAIN_ROOT=/home/r3d/.local/share/swiftly/toolchains/6.2.3 SWIFTC=/home/r3d/.local/share/swiftly/toolchains/6.2.3/usr/bin/swiftc make test-fast'
```

Linux 测试使用实际生产代码、Linux Swift 附带的 CoreFoundation/libdispatch，以及系统 RE2。工具链安装依据 [Swift Linux 官方指南](https://www.swift.org/install/linux/)。扩展引擎测试入口为 `scripts/run-search-tests-linux.sh`，设置 `SANITIZE=1` 可启用地址和未定义行为检查。

`scripts/check-macos-sources-linux.sh` 让 Linux 编译器读取共享 macOS SDK，检查全部 App/Bridge/Core 源码；它不执行链接或 GUI。`scripts/check-project-resources.py` 检查本地化、占位符、Xcode Swift 文件注册及 plist。

macOS 原生流程为 `make test-fast`（或 `scripts/run-core-tests.sh --fast`）、`xcodebuild`、`scripts/create-dmg.sh`，DMG 放 `artifacts/`。本次追加打包已完成原生快速回归和 arm64 安装包，原生界面验收尚未执行。Git 推送只能使用 `fork`，当前工作区未配置该 remote，因此保留为待审查的工作区修改。

完整问题清单见[项目检查与优化](optimization/2026-09-05-project-review.md)，执行经过见[工作日志](optimization/work-log.md)，实际检查结果及手工验收见[验证记录](optimization/validation.md)。
