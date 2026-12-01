# Agent Notes

- By default, build this project locally with `xcodebuild` and create the DMG with `scripts/create-dmg.sh`.
- GitHub Actions can still be used for verification when explicitly needed, using the local `gh` CLI.
- Always push code changes to the `fork` remote, not `origin`; use `git push fork main` for the main branch.
- After a successful local or GitHub Actions build, put the generated `.dmg` file in the local `artifacts/` directory.
- When downloading files from GitHub, use the macOS system proxy settings to speed up downloads when a proxy is configured.
- The downloaded `.dmg` is for manual testing by the user. Code changes should still be covered by appropriate automated checks such as unit tests where applicable.

## README and screenshot preferences

- Maintain [README.md](README.md) and [README_EN.md](README_EN.md) together. Describe the features users can operate in this repository. Verify examples, defaults and shortcuts against the implementation and its tests.
- Use the maintainer's [NetShift README](https://github.com/zihaveaDream/netshift#readme) as a presentation reference. Lead with what the app does and both downloads. Use a large, clickable search screenshot, caption related views in pairs, and group features by task.
- Keep upstream attribution in the final acknowledgements section. Give **ying-zhang/MacEverything**, **Everything** and **LINUX DO** one list item each, in both languages. Write original body copy and use this project's own screenshots.
- **Screenshots must contain no personal machine data.** Capture the real app views with a separate preferences profile and an index built from reviewed demo files. Inspect the pixels and image metadata before committing.

## Git and releases

- When identifying the latest development code, compare the live remote heads, local commits, and the working tree including untracked files. Preserve the complete development snapshot before integrating divergent histories.
- Distinguish preparing a release locally from publishing it. Follow the scope the user requested. A README formatting edit can go to `main` independently of a published version tag.
- For the commands and verification steps, see the [agent maintenance guide](docs/agent-maintenance.md).
