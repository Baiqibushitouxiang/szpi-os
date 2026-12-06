# BMP 顺序读取主机回归

在项目根目录运行：

```sh
python tools/tests/image_lifecycle/run.py --cmake /path/to/cmake
```

默认以提交 `f533ea612debfa743e757fb493d914cefffb2435` 为基线，结果写入被 Git 忽略的 `build-host-image-lifecycle/`。可以用 `--build-dir` 指定新的证据目录。`--baseline-only` 仅执行固定基线，用于在生产修改前保存证据。Windows 上可通过 `--generator "Visual Studio 18 2026"` 选择已安装的编译器；对应的 CMake 需支持该生成器。

本次 Windows 命令：

```sh
python tools/tests/image_lifecycle/run.py --cmake "C:/Program Files (x86)/Microsoft Visual Studio/18/BuildTools/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe" --generator "Visual Studio 18 2026"
```

`run.py` 用 `git show` 读取固定基线，用文件字节读取当前候选，从两份 `app_image.c` 原样提取 BMP 常量、读整数辅助函数及整个 `load_bmp()`，分别编译同一份 `test.c`。不复制或改写生产解码循环。测试替代 LVGL 文件 API 和堆分配，以内存文件记录 API 调用及注入错误；不链接 LVGL、ESP-IDF 或真实存储。

独立色板先定义 RGB565 颜色，再把它编码成 BMP 的 BGR / BGRA 数据，不复写被测转换公式。12 张成功图片分别检查每个输出像素，包含最大合法负高度 `-4096`。程序保存成功用例的原始 BMP 与 RGB565 字节，Python 再直接比较基线与候选的全部输出字节、文件散列及分配统计，仅允许 seek 次数不同。

覆盖范围：

- 24 / 32 位无压缩格式、top-down / bottom-up、行填充 0 / 1 / 2 / 3 字节、非默认像素偏移。
- 宽高与总像素上限，以及零尺寸、负宽度、过大尺寸、16 位和压缩格式的原有失败返回。
- 打开失败、两次分配分别失败、每个实际 seek 失败、头部及每一行读错 / 短读、自然头部 / 像素截断。
- 消费者释放返回缓冲后的 16 次重复打开，验证文件句柄与追踪分配归零。

历史版本为基线 172 个用例、候选 168 个。当前新增最大合法负高度的成功图片；仅候选再运行一份 58 B 的 `raw_h == INT32_MIN` 反例，断言返回 NULL、输出尺寸哨兵不变、文件关闭、零 seek / 分配和资源归零。旧基线的有符号取负存在未定义行为，因此跳过该新负例，报告中的 height_min_checked 明确记录执行口径。当前用例总数分别为 173 / 170，以生成的报告为准。5 行故障图片在基线有 5 次 seek，逐一注入失败；候选只保留循环前的 1 次 seek，少 4 个对应已删除的 seek 故障点。

证据文件：

- `report.json`：完整提交、生产源 / 提取片段 / 测试 / runner SHA-256，所有成功图片的输入 / 输出散列和 API / 堆统计。
- `baseline.json`、`candidate.json`：两个可执行程序的原始结果。
- `extracted/{baseline,candidate}/bmp_loader.inc`：实际参与编译的生产片段。
- `pixels/{baseline,candidate}/*.bmp`、`*.rgb565`：原始输入和完整输出字节。
- `configure.log`、`build.log`：编译器和主机构建日志。

这里的峰值只包含 loader 的 RGB565 输出与单行缓冲。重复打开由测试消费者交还像素缓冲，不覆盖实际 App 暂停、LVGL 对象销毁或全局图片缓存。结果验证解码与清理机制及 API 次数，不代表 TF 卡物理读取次数或开发板时延。
