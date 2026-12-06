# 发布准备与验收

本文记录立创实战派 S3 源码发布的范围和放行条件。面向现有开发板的源码、必要资源与复现配置进入仓库；日常使用数据与构建输出保留在本地。项目基于 [上游 SZPI-OS](https://github.com/niemingzhao/szpi-esp32s3) 继续优化，保留 [MIT 许可](../../LICENSE)、原作者版权与第三方来源。

## 准备状态

2026-12-06 已将 417 项冻结源码首次导入公开仓库 [Baiqibushitouxiang/szpi-os](https://github.com/Baiqibushitouxiang/szpi-os)，导入提交为 [`a9b5cd0130bd5016a5b70663f60a6e884f6f83f8`](https://github.com/Baiqibushitouxiang/szpi-os/commit/a9b5cd0130bd5016a5b70663f60a6e884f6f83f8)。独立源码副本已完成依赖还原与构建，最终 `085de5a1` 已完成实板写入、独立摘要和启动验证。容器 Git 所有权修复提交 [`de84458467fa8039bf7c3e57e6be07f54352163a`](https://github.com/Baiqibushitouxiang/szpi-os/commit/de84458467fa8039bf7c3e57e6be07f54352163a) 的推送与 PR 两次云端 CI 均通过；构建来源、摘要和验收边界见 [云端构建记录](02-dependency-baseline.md#linux-actions-构建与产物记录)。

| 项目 | 当前状态 | 放行条件 |
| --- | --- | --- |
| 项目定位与来源 | 已整理 | README、许可与源码头信息一致 |
| 源码与忽略规则 | 已整理 | 按 [发布清单](01-source-manifest.md) 检查实际暂存内容 |
| 组件基线 | 原始校验与独立还原构建通过 | 最终交互修复已同步复测，保留锁文件哈希 |
| SDK 基线 | 29 仓原始内容审计通过 | 记录 SDK commit、工具链及缺失示例链接边界 |
| 目录 App、交互与文档集成 | 生产源码已冻结并通过主机测试 | 后续优化各走独立 PR，保留固定 head 的检查结果 |
| 无硬件检查 | 主机回归、本机清洁构建和两次云端 CI 通过 | 最终待合并 head 的 checks 单独复核 |
| 实板行为 | 最终固件写入、摘要与启动通过 | 继续按交接记录各外设与交互的验收边界 |
| GitHub 仓库与登录 | 417 项源码已导入公开仓库 | 合并与发布由维护者按 PR 流程执行 |
| 自动发布流程 | CI 已真实构建并上传 artifact | 人工 Release 流程尚未触发，不作为已验证发布结果 |

历史日常基线、回退固件和已完成的硬件实验见 [开发交接](../../HANDOFF.md)。本次源码准备不改变硬件状态。

## 仓库确认与冻结

维护者在本机交互登录 GitHub CLI，不将 token、密码、cookie、完整凭据配置或登录二维码写入日志、PR 和文档。登录后仅记录用户名、仓库标识、权限与默认分支等必要结果：

```powershell
gh auth status --hostname github.com
gh api user --jq .login
gh repo view OWNER/REPO --json nameWithOwner,url,defaultBranchRef,viewerPermission
```

`OWNER/REPO` 由用户明确给出。目录名、上游链接与相似仓库名不作为目标仓库证据。若当前源码没有 Git 元数据，而目标仓库已有历史，在独立目录克隆目标仓库后导入已冻结的发布文件，保留远程历史。

并行开发完成后，集成人员先复核所有任务的结果与最终写入范围，再固定本轮源码提交。冻结前只更新准备材料；提交、推送、PR 与合并按 [协作流程](03-contribution-flow.md) 执行。

## 首次推送前检查

1. 对照 [发布清单](01-source-manifest.md) 检查暂存文件；特别核对依赖锁、工程兼容层、示例媒体及 Android 源码。检查新文件是否被过宽的忽略规则吞掉。
2. 只在本地扫描待发布内容中的凭据、设备数据、备份镜像、绝对路径与大文件；报告路径、规则和处理结果，隐藏命中的具体值。
3. 复核 [CI 工作流](../../.github/workflows/ci.yml) 只读构建并上传 artifact；依赖还原须早于使用 LVGL 的静态检查。[发布工作流](../../.github/workflows/release.yml) 只接受人工 `workflow_dispatch`，核对已合入默认分支的既存标签与源码版本；`publish` 默认为关闭，显式开启后才创建 Release。两份流程均不修改版本、提交固件或推送主分支。
4. 在独立源码副本中还原组件，使用独立构建目录，记录 SDK、编译器、默认配置与锁文件。避免复用原开发目录的增量产物作为清洁构建证据。
5. 运行无硬件检查与改动相关的主机测试。硬件验证由集成人员按当前源码执行；测试日志区分自动检查、主机测试和实板测量。
6. 检查最终 diff、PR 描述、许可证与链接。只有实际内容变更才创建提交。

## 固件与 Release 记录

发布源码与发布固件分别留证。固件通过 GitHub Release 资产或 CI artifact 分发；源码分支只保存必要源码与配置。每份固件至少记录：

- 项目提交 SHA、分支或 tag、默认配置与依赖锁哈希。
- ESP-IDF commit、工作区补丁状态、编译器版本、构建命令与结果。
- 目标板卡、相机型号、分区文件、镜像类型、文件大小、完整 SHA-256 与烧录偏移。
- 验收项、负载、持续时间、实测数据、已知问题与对应回退条件。

factory App 是应用分区镜像；合并镜像包含 bootloader、分区表与 App。交接中的 `8078530f` 是历史 factory App 的 SHA 前缀，不能据此套用合并镜像的 `0x0` 偏移。使用 Release 资产时以该次完整元数据为准。

## 发布完成记录模板

```text
Repository: OWNER/REPO
Base branch:
Reviewed head SHA:
PR URL:
Checks and build:
Board verification:
Merge commit:
Release tag / assets:
Known limitations:
```

未完成的能力明确标为待验收。Android 手机中继的主机测试与 APK 构建结果，分别于手机和实板端到端结果记录。
