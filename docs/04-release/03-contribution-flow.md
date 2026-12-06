# 主题分支、PR、review 与合并

所有优化以用户明确指定的 GitHub 仓库为目标，保留现有仓库历史与上游来源。开发、测试和合并以同一个最终 head 提交为依据。首次发布前的仓库确认与 CI 调整见 [发布准备](00-release-readiness.md)。

## 分支与首次导入

有远程历史时，先获取真实默认分支，在独立克隆目录或 worktree 中创建主题分支。没有 Git 元数据的源码目录先完成发布清单与内容冻结，再导入目标仓库的主题分支。空仓库是否需要初始导入，由用户明确指定目标后处理。

```powershell
gh repo view OWNER/REPO --json nameWithOwner,defaultBranchRef,viewerPermission
git fetch origin
# BASE 使用查询到的默认分支；TOPIC 描述这一项实际改动
git switch -c TOPIC origin/BASE
```

一个 PR 聚焦一组可解释的变化。并行开发按文件或目录划分写入范围，集成人员核对所有任务完成后再审查总 diff。提交信息说明变化本身，避免只为触发流水线创建空提交。

## 提交前

- 复核 [源码清单](01-source-manifest.md)，只暂存计划内源码与配置。
- 运行静态自检、工具测试、改动相关的主机测试与构建，保存简明结果。
- 功能变化补充可复现步骤，区分主机结果、实板结果和待验收能力。
- 使用 `git diff --cached --check`、`git diff --cached --stat` 和最终 diff 检查格式与范围。

下面的提交和推送步骤用于冻结且检查通过的真实主题分支，路径按本次 PR 的实际变更填写：

```powershell
git add -- README.md .gitignore docs/04-release
git diff --cached --check
git diff --cached --stat
git commit -m "docs: prepare SZPI-OS for the LCSC S3 board"
git push -u origin HEAD
```

后续代码 PR 使用对应代码路径和描述。Git 提交作者采用维护者本机已核实的身份配置。

## PR 与独立 review

PR 记录目标板卡、问题、改动、测试与已知边界。通过正文文件提交说明，避免终端转义破坏多行内容：

```powershell
gh pr create --repo OWNER/REPO --base BASE --head TOPIC --title "Describe the concrete change" --body-file PR_BODY_FILE
```

review 至少检查：构建输入与依赖完整性、五层调用方向、资源生命周期与错误路径、UI 任务与锁、持久化兼容性，以及测试证据是否对应当前提交。文档 PR 重点检查项目来源、功能边界、链接和发布范围。作者处理意见后记录新的 head，审查者复核最终 diff。

## 更新基线与 rebase

合并前确认默认分支的最新状态。若基线变化，先 rebase，再重新执行受影响检查并复核最终 diff：

```powershell
git fetch origin
git rebase origin/BASE
# 逐个解决冲突，检查修改，再继续
git rebase --continue
```

`rebase --continue` 仅在 rebase 正因冲突暂停时执行。解决冲突时按当前架构与实际运行结果判断，避免机械选择整份文件。

如果主题分支还未推送，正常推送即可。已推送且确由当前作者独占的 PR 分支，可在核对远端 head 后用带明确期望 SHA 的 lease 更新；多人共享分支先协调，必要时新建整合分支。主分支通过 PR 合并，不强推。

```powershell
# EXPECTED_REMOTE_HEAD 是 rebase 前已核实的远程主题分支 SHA
# 仅用于自己独占的主题分支
git push --force-with-lease=refs/heads/TOPIC:EXPECTED_REMOTE_HEAD origin HEAD:refs/heads/TOPIC
```

rebase 或冲突解决会改变被审查内容，旧的测试与 review 记录须针对新 head 重新确认。

## 最终合并与回查

确认 PR checks、review、分支规则与最终提交一致后，使用仓库允许的合并方式。以下示例使用 merge commit，并锁定审查过的 head：

```powershell
gh pr checks PR_NUMBER --repo OWNER/REPO
gh pr view PR_NUMBER --repo OWNER/REPO --json headRefOid,reviewDecision,mergeStateStatus,statusCheckRollup
gh pr merge PR_NUMBER --repo OWNER/REPO --merge --match-head-commit REVIEWED_HEAD
```

仓库要求 squash 或 rebase merge 时，使用相应方式并仍锁定最终 head。合并后回查远程默认分支、PR 状态与合并提交；记录发布标记和固件验收边界，再清理已合并的主题分支。发现新问题时新建修复 PR，保留可追溯历史。

发布工作流只消费已合并、已核实的提交，构建固件并上传资产。版本号变化走独立可审查提交；自动化不将构建缓存或固件回写共享主分支。
