# 目录模块流式加载回归

运行（Windows，当前工作站的 MSVC 和 ESP-IDF 主机工具）：

```text
python tools/tests/app_modules/run.py --build D:/Code/xiaozhi/backups/module-stream-candidate
```

运行器从当前 `main/framework/src/fw_script.c` 提取真实目录应用绑定，与工程所带 Lua 一起编译；仅将 TF 卡挂载点重映射为构建目录下的 `sdcard`。固件构建和物理 TF 卡均不参与。可用 `--source` 指定保存的旧源文件复算基线。脚本目前使用此工作站的工具链路径；迁移机器需调整 `run.py` 中的 MSVC、CMake、Ninja 路径。

测试覆盖模块缓存（包括 false/nil）、UTF-8 BOM、文本限制、128 KiB 边界、循环与六层嵌套限制、路径检查、失败重试和新会话隔离。测试结束要求 Lua 分配器的存活字节归零。

内存测点使用 122,880 字节的纯注释模块（无返回值，绑定按约定缓存为 true），记录一次模块加载相对调用前的 Lua 分配峰值和强制 GC 前的存活增量。它用于隔离源码缓冲开销，不代表真实业务模块的总占用或 TF 卡加载速度；统计也不含 C 标准库的 FILE 缓冲。

改动前后记录分别保存在工作区 `backups/module-stream-baseline.log` 和 `backups/module-stream-candidate.log`。旧实现的提取绑定保存在基线构建目录的 `bindings.inc`，请勿用新实现覆盖该基线目录。

## 脚本扫描尺寸查询回归

```text
python tools/tests/app_modules/scan_run.py --build build-host-scan-utf8-final
```

该运行器从基线提交和当前工作树直接提取真实 `svc_storage` 迭代器、`fw_script_scan` 及其静态辅助函数，编译成独立主机程序。仅替换目录 API 的主机适配、挂载点和观测包装；生产扫描、扩展名、元信息、深度与容量逻辑保持原样。基线默认是 `de84458467fa8039bf7c3e57e6be07f54352163a`，可用 `--baseline-ref` 指定本地 Git 中的其他提交。

夹具在 `--build` 下建立临时目录，结束即清理；不访问物理 TF 卡。默认包含空目录、1200 个混合媒体与 18 个可见脚本的 ASCII 场景，以及 12 个媒体与 3 个脚本的中文场景；深度与长路径边界继续覆盖。中文场景逐项断言完整 path/name/desc 等于显式预期，覆盖中文目录、文件名、元信息和 `.LUA` 扩展名。旧接口继续读取文件尺寸，无尺寸模式验证 `DT_DIR` / `DT_REG`、`DT_UNKNOWN` 回退、`stat` 失败、打开与分配失败、容量提前结束及句柄归零。全部目录项强制为未知类型时，候选结果也要与已知类型一致。

每个容量先预热 3 次，再记录 31 次主机耗时；三个场景、两版、三个容量共 558 条原始 `*.jsonl`，每条含目录、迭代器、文件存活计数并要求为 0。`report.json` 还保存完整 HEAD、工作树改动清单和生产 / 测试文件的 UTF-8 / LF 文本 SHA-256；发布证据应在提交后从干净工作树生成，保留旧报告并使用独立新目录。中文实际条目另存 `utf8-*-entries.json`。核心对照是 `stat` 次数和结果内容；FatFs VFS 能复用 `readdir` 的 stat 缓存，因此调用减少量不等于物理 TF 卡访问减少量。主机缓存、文件系统和观测包装也会影响耗时，这些时间不表示 TF 卡或设备端性能。

Windows 基线与候选共用 W 版本文件 API 和严格 UTF-8 转换，转换失败立即断言，不使用替换字符；该主机测试不验证实板 FatFs 编码配置。默认使用与上方模块测试相同的 MSVC / CMake / Ninja，可通过 `--vcvars`、`--cmake`、`--ninja` 指定路径；POSIX 使用 PATH 中的 C 编译器、CMake 和 Ninja。
