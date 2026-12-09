# 源码发布清单

本清单用于冻结后的首次导入与后续 PR review。规则由根目录 [.gitignore](../../.gitignore) 落实，实际暂存内容仍需逐项复核。详细路径见 [source-files.txt](source-files.txt)。2026-12-06 首次导入 [`a9b5cd0130bd5016a5b70663f60a6e884f6f83f8`](https://github.com/Baiqibushitouxiang/szpi-os/commit/a9b5cd0130bd5016a5b70663f60a6e884f6f83f8) 共 417 项文件，初始清单文本 SHA-256 为 `d5cca22a6f28fa125f78a60bbb3dd5387c07ec36136d6eaa469a8e346b1409ce`。

当前临时媒体诊断分支以 `0eba1854ad8af93703c881510610a11b341131ec` 的 442 项源码为基础，新增[诊断说明](../03-design/iterations/media-autocheck/README.md)与[诊断源码](../../tools/media_autocheck.c)，清单共 444 项，与此分支待提交路径集合一致。工作流仅在临时诊断分支显式开启 `SZPI_MEDIA_AUTOCHECK`；日常 CMake 选项保持默认 OFF。用户歌曲、TF 卡数据、凭据、设备备份及本机证据目录均未新增至源码。后续新增或删除源码时同步更新清单。

## 纳入源码仓库

| 范围 | 内容与理由 |
| --- | --- |
| [README](../../README.md)、[LICENSE](../../LICENSE) | 立创实战派 S3 项目定位、使用入口、原作者版权与许可 |
| [main](../../main/) | 五层工程源码、内嵌脚本与资源、组件依赖清单 |
| [工程 CMake](../../CMakeLists.txt)、[分区表](../../partitions.csv)、[默认配置](../../sdkconfig.defaults) | 构建入口、单 factory 分区与板卡默认策略 |
| [dependencies.lock](../../dependencies.lock) | 固定公开组件版本，避免每次构建重新解析到不同版本 |
| [工程兼容层](../../main/drivers/compat/) | 相机缓存行对齐、接收块及诊断构建生成逻辑，实际由工程 CMake 引入 |
| [packages](../../packages/) | 可安装的 UTF-8 `.szapp` 示例包 |
| [目录 App 示例](../../examples/directory-apps/media-shelf/) | 入口、模块、必要图片与短 WAV；用于重现目录应用行为 |
| [Android 工程](../../companion/android/) | BLE 中继源码、Gradle 配置与使用说明，排除本机 SDK 路径、签名与输出 |
| [tools](../../tools/) | 自检、测试、字体与图标生成器、诊断源码 |
| [docs](../)、[开发交接](../../HANDOFF.md)、[handoff](../../handoff/) | 需求、架构、已知验收边界与经过本地检查的配置快照 |
| [docker](../../docker/)、[开发容器](../../.devcontainer/)、[工作流](../../.github/workflows/) | 可审查的开发配置；CI 只读构建并上传 artifact，Release 显式人工触发 |
| [AGENTS](../../AGENTS.md) 与根目录格式化、pre-commit 配置 | 协作与检查规则；其中历史机器路径作为历史背景，当前使用说明采用仓库相对路径 |

## 保留的二进制示例

下列小型资源由目录 App 直接使用，应随示例提交。它们是 `.bin` 与音频默认排除规则的精确例外；不对整个媒体目录放行。

```text
examples/directory-apps/media-shelf/assets/harbor.bin   18,444 bytes
examples/directory-apps/media-shelf/assets/sail1.bin    13,836 bytes
examples/directory-apps/media-shelf/assets/sail2.bin    13,836 bytes
examples/directory-apps/media-shelf/assets/sail3.bin    13,836 bytes
examples/directory-apps/media-shelf/assets/sail4.bin    13,836 bytes
examples/directory-apps/media-shelf/assets/sail5.bin    13,836 bytes
examples/directory-apps/media-shelf/assets/sail6.bin    13,836 bytes
examples/directory-apps/media-shelf/assets/chime.wav   64,044 bytes
```

工程内的字体、图标 C 资源属于固件编译输入；工具目录中的 Noto Sans SC 字体及其 [SIL OFL 1.1 许可](licenses/NotoSansSC-OFL.txt) 属于资源生成输入。已核对源字体的内嵌版权、家族名称和许可记录，许可原文取自 [Google Fonts 官方目录](https://github.com/google/fonts/blob/main/ofl/notosanssc/OFL.txt)。Android 的 `gradle-wrapper.jar` 是构建启动依赖，采用精确例外保留。修改生成器后按已有工具重新生成并 review 差异，避免把它们误当缓存删除。当前工程 CMake 与源码未发现公开 CA 证书文件作为编译输入；以后新增时须逐个核实并保留必需的公开证书，私钥继续排除。

## 留在本地或作为独立发布资产

| 范围 | 处理方式 |
| --- | --- |
| 托管组件下载目录 | 本地保留，按锁文件还原；核验与补丁边界见 [依赖基线](02-dependency-baseline.md) |
| 固件与 Android 构建目录、生成配置、对象文件、ELF、map、APK | 忽略，发布需要的固件单独上传 Release / artifact |
| flash、NVS、分区备份、诊断 dump | 本地留存，发布源码前确认未进入暂存区 |
| TF 卡 / SPIFFS 运行时数据、照片、录音、文档、安装数据 | 忽略，示例资源使用上面的精确名单 |
| token、Wi-Fi 密码、cookie、私钥、签名库、服务账户文件 | 本地管理，日志与审查只记录脱敏结果 |
| SDK、工具链、缓存、虚拟环境、IDE 本机配置 | 不纳入项目源码，记录版本与安装方法 |
| 合并固件与其他大型二进制 | 使用 Release 资产或 artifact，附大小、完整 SHA-256 和镜像类型 |

忽略规则只影响尚未跟踪的文件。首次接入已有仓库时，还需查看其历史与当前索引中是否已经包含上述内容；清理历史应另行 review，不通过强推共享主分支处理。

## 冻结后的清单检查

在真实仓库的主题分支上执行以下只读命令，核对新增和已跟踪文件，再进入提交步骤：

```powershell
git status --short
git ls-files
git ls-files --others --exclude-standard
git diff --cached --stat
git diff --cached --check
git check-ignore -v -- dependencies.lock main/drivers/compat/camera_cache_align.c
git check-ignore -v -- examples/directory-apps/media-shelf/assets/harbor.bin
```

关键源码应处于可纳入状态，预期不匹配忽略规则时，`git check-ignore` 返回非零是正常结果。文件列表也要检查未被 `.gitignore` 覆盖的临时路径；含账号配置的内容只在本地审查，避免输出原文。
