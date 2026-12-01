# MacEverything 维护指南

从仓库根目录执行下列命令。日常约定见 [AGENTS.md](../AGENTS.md)。涉及版本、分支或发布状态时，以本次检出的源码和 GitHub 实际记录为准。

## 更新双语 README

1. **盘点功能。** 从搜索窗口、菜单、设置、结果行、CLI、HTTP 和 MCP 的用户入口开始，沿代码确认实际行为。用提交与[变更记录](changelog/README.md)定位本项目增加的能力。维护工作区文档时计入未提交改动，写发布说明时用 `git diff <上一版本标签>..HEAD` 核对实际进入待发布提交的差异。
2. **用用户任务组织内容。** 双语首页给出一句产品定位、两种芯片的下载入口和章节导航。重点说明离线盘查找、缓存恢复、独立标签查询、结果预览与操作等场景。查询细节和可复现基准链接到现有文档。性能数字应带上语料、缓存条件、测量阶段及单位。
3. **核对两种语言。** 对齐功能范围、查询示例、按键、版本与 DMG 文件名。相关用法变更时，同步内置帮助和本地化文案。正文使用本项目的素材与表述。末尾的三个致谢链接各占一条，许可证另列。[中文 README](../README.md) · [English README](../README_EN.md)
4. **检查渲染。** 运行 `git diff --check`，在 GitHub 风格的 Markdown 渲染器中查看表格、图片和锚点，特别留意查询中的 `|` 被误作表格分隔符。修改标题后，用 `rg -n 'README(_EN)?\.md#' docs` 检查反向链接。发布文档后可从 GitHub 页面复核展示效果。

以下几处曾在文档与实际行为之间出现偏差，后续修改时从这些入口复核。

| 核对项 | 已验证的行为及实现入口 |
| --- | --- |
| 全文模式 | 新安装时索引开关开启，扩展名列表为空。首次需在「索引文件信息 → 内容设置」添加扩展名并应用。`infile:` 仅在开头触发，余下整段为字面搜索词，因此 `infile:TODO ext:cpp` 会查找包含空格的整段文本。全文命中来自本机索引。[默认设置](../MacEverything/App/AppSettings.swift) · [扩展名初始化](../MacEverything/Core/ContentIndex.cpp) · [输入解析](../MacEverything/App/SearchInput.swift) |
| 文件结果与全文结果 | 文件名结果的 `Cmd+单击` 切换多选，`Cmd+双击` 在 Finder 定位。全文结果也支持 `Cmd+单击` 定位。查看具体结果行及键盘处理，区分搜索框焦点与列表焦点。[文件结果](../MacEverything/App/ResultRow.swift) · [全文结果](../MacEverything/App/ContentResultRow.swift) · [键盘处理](../MacEverything/App/ResultListKeyHandler.swift) |
| 设置及集成 | 从设置的默认值追踪到实际读取它的视图或引擎。HTTP 以路由中的方法、路径、参数为准。MCP 以实际注册的工具与传参为准。设置标签、自动补全词和历史帮助中的描述也要核实。[HTTP 路由](../MacEverything/Core/HttpServer.cpp) · [MCP 工具](../MacEverything/CLI/mcp_main.cpp) · [内置语法帮助](../MacEverything/App/SearchSyntaxHelpView.swift) |

## 制作安全的界面截图

- **准备素材。** 在专用临时目录下，从目标提交导出经过检查的少量源码或说明文件，或新建演示文件。使用中性目录名和示例时间。仅对这些文件建立演示索引，全文示例也要检查实际命中片段。设置、历史和卷目录使用独立的演示数据。真实账户名、个人路径、主机名、磁盘标识、历史查询、桌面或其他窗口都不应入图。
- **渲染真实界面。** 可复用交互测试的 Debug 模块链接方式，在独立的辅助进程中用 `SearchServiceModel(startImmediately: false)` 和 `NSHostingView` 加载生产视图。搜索图用 `DirectoryScanner` 与生产索引引擎扫描下例的演示目录。设置与帮助图可直接打开对应窗口。给辅助应用独立的 bundle ID 和偏好目录（辅助进程可用 `CFFIXED_USER_HOME`），只截目标窗口或结果区域。构建和捕获中间文件放在忽略的 `build/` 下。[交互测试入口](../scripts/run-search-interaction-tests.sh) · [生产视图的测试用法](../tests/test_search_interactions.swift)
- **验收成图。** 放大查看每张最终图片，用 OCR 复查路径、列表、状态栏和片段。检查 PNG 的文字注释、EXIF/XMP/GPS 及设备颜色配置，按需以标准 sRGB 重新导出并复看。发现私人信息时回到隔离数据重新截图。将通过检查的成品放入 [assets/screenshots](../assets/screenshots)，两种语言共用图片，分别说明截图版本、演示语料和画面内容，并提供替代文字。现有排版的主图宽 880、配对图各宽 430，可点击看原图。

下面是最小的文件名搜索语料，适合演示 `search ext:swift`。要说明某个已发布版本时，将 `HEAD` 换成对应标签。

```sh
demo_dir=$(mktemp -d /tmp/MacEverything-Demo.XXXXXX)
git archive HEAD -- MacEverything/App/SearchInput.swift MacEverything/App/SearchOptions.swift \
  | tar -x -C "$demo_dir"
```

## 判断哪个分支包含完整开发代码

```sh
git remote -v
git remote get-url --push fork
git worktree list
git status --short --branch --untracked-files=all
git ls-remote --symref fork HEAD 'refs/heads/*'
git fetch fork
git branch -vv
```

选择上一步确认的比较分支，例如 `git rev-list --left-right --count HEAD...fork/win-everything`。左列为本地独有提交数，右列为远端独有提交数。再用 `git log --left-right --cherry-mark --oneline` 加上同一比较范围查看补丁是否等价。`main` 跟踪的 `origin/main` 可能比刚推送的 `fork/main` 滞后，提交日期也无法说明工作树是否完整。

合并前先核对未跟踪的源码、测试、资源与文档。只看 `git diff` 会漏掉它们。把确认要保留的文件加入暂存区，在开发分支提交可恢复的快照，保留个人数据、缓存和安装包在提交之外。分支分叉时，对照远端独有改动逐项解决冲突。合并后用 `git merge-base --is-ancestor` 分别检查快照和远端提交是否被 `main` 包含，再用 `git diff <快照提交> main` 核对最终文件内容。回答时区分工作区、已提交分支头和远端发布版本。

## 本地验证与打包

版本号和构建号取自 [Info.plist](../MacEverything/Info.plist)。正式发布前检查远端已有标签、递增相应版本字段，更新双语下载链接、`docs/releases/<标签>.md` 和[变更索引](changelog/README.md)。以下为仓库现行的 macOS 14 双架构流程。

```sh
version=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' MacEverything/Info.plist)
arch=$(uname -m)
scripts/build-release-deps.sh "$arch"
deps="$PWD/build/release-deps/$arch"
RE2_PREFIX="$deps" RE2_DEPENDENCY_ROOT="$deps" make -B test-fast

ARTIFACT_DIR="$PWD/artifacts/$version" \
  RELEASE_BUILD_ROOT="$PWD/build/release-$version" \
  scripts/build-release-dmgs.sh arm64 x86_64
```

- 上例使用 CMake 构建固定版本的 RE2 与 Abseil。已有兼容前缀时可复用。`make -B` 适合切换依赖后强制重编已有测试程序，日常回归用 `make test-fast`。Makefile 的 `RE2_PREFIX` 和 Xcode 的 `RE2_DEPENDENCY_ROOT` 应指向同一前缀。[测试目标](../Makefile) · [依赖准备](../scripts/build-release-deps.sh)
- Homebrew 库即使架构匹配，也可能声明高于应用要求的最低 macOS 版本。发布脚本会检查应用、MCP 和嵌入动态库的 Mach-O 架构、系统下限、加载路径及应用签名，再创建和校验 DMG。按架构指定依赖时使用 `ARM64_RE2_DEPENDENCY_ROOT` 和 `X86_64_RE2_DEPENDENCY_ROOT`。重复打包同一版本时选择新的输出目录，保留需要对比的旧包。[打包脚本](../scripts/build-release-dmgs.sh) · [二进制检查](../scripts/verify-release-binaries.py)
- 区分原生测试、Rosetta 回归、静态部署目标检查与最低版本真机验收。交付时说明实际执行了哪些。DMG 放在忽略的 `artifacts/` 供手测，正式分发使用 Release 附件。

## 推送和验收 GitHub Release

以用户本次要求决定交付范围。「后续想推送」可以先合并、测试、准备本地标签与安装包。明确要求推送代码、文档和产物时，跟进到正式附件可下载。普通文档修订只需按约定推 `main`，已经发布的版本标签保留原指向。

1. **确认目标。** 本项目的推送目标是名为 `fork` 的 remote，对应 `zihaveaDream/MacEverything`。`origin` 与 `fork` 可以指向同一仓库。如果本地缺少 `fork`，用已确认的目标 URL 建立别名。私有仓库使用已授权的 `gh` 查询，匿名访问的 404 不能判定分支或 Release 不存在。宿主没有 `gh` 时，可使用已有授权的本机环境，例如通过 `orb -m ubuntu bash -lc 'gh auth status --active'` 检查 Orb Ubuntu。
2. **推送已验证的提交。** 取 `tag="v$version"`，先查 `git ls-remote --tags fork "refs/tags/$tag" "refs/tags/$tag^{}"`。新版本可以用 `git tag -a "$tag" -m "MacEverything $version" main` 创建本地标签，再确认 `git rev-parse "$tag^{commit}"` 与预期提交一致。已授权发布时，先用 `git push --dry-run --atomic fork main "$tag"` 预演，再执行 `git push --atomic fork main "$tag"`。
3. **跟对工作流。** 同次推送可能产生 SHA 相同的 `main` 和标签两次运行。使用下面的查询，以 `headBranch` 选择标签运行的 ID，通过 `gh run watch <运行ID> -R "$repo" --exit-status` 等到完成。`v*` 标签推送在两个架构的测试和打包均成功后创建 Release。失败时检查对应 job 日志。恢复后核对 Release 和两份正式附件。[工作流](../.github/workflows/build-macos.yml)

```sh
repo=zihaveaDream/MacEverything
tag="v$version"
sha=$(git rev-parse "$tag^{commit}")
gh run list -R "$repo" --workflow build-macos.yml --commit "$sha" \
  --json databaseId,headBranch,status,conclusion,url
gh release view "$tag" -R "$repo" --json tagName,isDraft,isPrerelease,assets,url
```

4. **验收正式附件。** 把 Release 的两个安装包下载到独立目录。下载 GitHub 文件前检查 `scutil --proxy`，有系统代理配置时让下载工具使用该代理。将下载件大小、SHA-256 与 GitHub 上对应附件的 `size`、`digest` 比较，分别运行 `hdiutil verify`。只读挂载 DMG 可进一步核对应用版本、签名和架构。工作流默认上传两个 DMG。交付包含 `SHA256SUMS` 时，用通过校验的**正式下载件**生成并上传。CI 与本机独立构建可能产生不同摘要。

```sh
download_dir="$PWD/artifacts/$version/github"
mkdir -p "$download_dir"
gh release download "$tag" -R "$repo" --pattern 'MacEverything-*.dmg' --dir "$download_dir"
gh api "repos/$repo/releases/tags/$tag" --jq '.assets[] | [.name,.size,.digest] | @tsv'
(
  cd "$download_dir" || exit 1
  shasum -a 256 MacEverything-arm64.dmg MacEverything-x86_64.dmg
  hdiutil verify MacEverything-arm64.dmg && hdiutil verify MacEverything-x86_64.dmg
)
```

慢速下载如需分段重试，逐段检查 HTTP 206、`Content-Range` 和长度，合并后再次核对 GitHub 的完整文件摘要。下载凭据和带签名的临时 URL 保留在已授权的进程中。交付时给用户稳定的 Release 与附件链接，并说明实际验证结果。
