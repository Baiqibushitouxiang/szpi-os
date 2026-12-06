# 目录模块流式加载回归

运行（Windows，当前工作站的 MSVC 和 ESP-IDF 主机工具）：

```text
python tools/tests/app_modules/run.py --build D:/Code/xiaozhi/backups/module-stream-candidate
```

运行器从当前 `main/framework/src/fw_script.c` 提取真实目录应用绑定，与工程所带 Lua 一起编译；仅将 TF 卡挂载点重映射为构建目录下的 `sdcard`。固件构建和物理 TF 卡均不参与。可用 `--source` 指定保存的旧源文件复算基线。脚本目前使用此工作站的工具链路径；迁移机器需调整 `run.py` 中的 MSVC、CMake、Ninja 路径。

测试覆盖模块缓存（包括 false/nil）、UTF-8 BOM、文本限制、128 KiB 边界、循环与六层嵌套限制、路径检查、失败重试和新会话隔离。测试结束要求 Lua 分配器的存活字节归零。

内存测点使用 122,880 字节的纯注释模块（无返回值，绑定按约定缓存为 true），记录一次模块加载相对调用前的 Lua 分配峰值和强制 GC 前的存活增量。它用于隔离源码缓冲开销，不代表真实业务模块的总占用或 TF 卡加载速度；统计也不含 C 标准库的 FILE 缓冲。

改动前后记录分别保存在工作区 `backups/module-stream-baseline.log` 和 `backups/module-stream-candidate.log`。旧实现的提取绑定保存在基线构建目录的 `bindings.inc`，请勿用新实现覆盖该基线目录。
