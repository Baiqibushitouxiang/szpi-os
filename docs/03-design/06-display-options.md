# 实战派 ESP32-S3 显示同步与触摸延迟选项

### 新增离线算法对照

[桌面横移回放](../../tools/home_dirty_replay.py)（主机 Python + Pillow，不访问硬件）读取工程内的 16 个图标，使用近似卡片布局和替代文字，在 320×174 像素区域正向、反向移动两页。每次更新后将结果与完整重绘逐字节比较。以下是模型中的**像素传输量**，基准为整块重画；不含主控比对开销、设置窗口耗时及面板扫描，不等价于帧率或可见撕裂程度。

| 单步位移 | 32×8 分块差分、合并设窗 | 假设面板横向环形滚动可用 |
| --- | ---: | ---: |
| 1 像素 | 92.6% | 38.2% |
| 4 像素 | 92.9% | 39.2% |
| 16 像素 | 93.1% | 42.9% |

差分路径在最多 24 个窗口内工作，碎片过多退回变化外接框；设窗等价成本 32 和 128 像素的两种假设在表列位移下结论一致。它不是所有差分策略的下界。环形模型只补移入列；假设滚动影响全屏，所以每步也重绘桌面带外所有 66 行，以保持它们静止。模型只证明每次更新结束时像素正确，不证明变更起始地址与补写之间没有瞬间混帧。

实板前置条件：先确认条纹只随运动出现；若停住仍有斜纹，优先对比静态测试图、背光与屏摄效应。运动场景先用一次写入的四角编号和非对称条纹验证滚动轴、方向、回绕与恢复，分别试向左、向右；不支持则不部署此路径。即使可滚，也应测状态栏补偿、手指反向、退出应用归零及光学撕裂，不能凭 API 调用成功作为验收。

2026-12-05，针对板载 2.0 寸 ST7789 SPI 屏、SZPI-OS 横屏桌面。此次核查使用立创接口原理图、控制器原厂手册、本机源码及已有 UART；未连接设备。**原板 J4 没有 TE 引脚，当前固件没有面板扫描相位反馈。** 优先缩短大面积更新占用 SPI 的时间；要判断实际撕裂方向或宣称已消除撕裂，需要单独的光学证据。

## 接线与方向

| 问题 | 可从证据得出的结论 |
|---|---|
| TE 是否引到主板 | 立创原理图的 TFT 接口 J4，1 至 5 脚依次为 DC、SDA、CS、RST、SCL，6 至 10 脚为 GND、VDD、GND、BL_A、BL_K，11、12 为接地焊脚。没有 TE 或独立 SDO。已公开的接口无法将 TE 送到 ESP32-S3；裸玻璃、屏模组背面是否另有测试点以及手头实物的板修订号仍未核实。[立创第 1 章](https://wiki.lckfb.com/zh-hans/szpi-esp32s3/beginner/introduction.html) · [J4/J5 原理图原图](https://wiki.lckfb.com/storage/images/zh-hans/szpi-esp32s3/beginner/introduction/introduction_20241014_161953.png) |
| 固件可控哪些线 | J4 的 DC、SDA、SCL 对应 GPIO39、40、41，CS 由 PCA9557 BIT0 控制，GPIO42 控制背光。J4.4 和触摸 J5.5 在图上标为 RESET；固件将专用复位 GPIO 配成 NC。触摸 J5.2 的 EINT 单独画叉，无 MCU 事件线。背光 PWM、触摸控制器和摄像头的 VSYNC 均不能给出 TFT 的扫描相位。[接口原图](https://wiki.lckfb.com/storage/images/zh-hans/szpi-esp32s3/beginner/introduction/introduction_20241014_161953.png) · [LCD 驱动](../../main/drivers/src/drv_st7789.c) · [触摸驱动](../../main/drivers/src/drv_ft6336.c) |
| 主控按什么顺序写 | 立创给出原生 240×320、ST7789 和 SPI，例程与本机均交换 XY 并镜像 X。ESP-IDF 的 RGB 顺序从零构造 MADCTL，`swap_xy(true)` 置 MV，`mirror(true,false)` 置 MX、清 MY，故基线发送值可推为 **0x60**。普通横屏 flush 按逻辑 y 从小到大分条，条内沿逻辑 x 提交连续像素。这里的值来自软件路径，未经面板寄存器回读。[立创第 9 章与 06-lcd 例程](https://wiki.lckfb.com/zh-hans/szpi-esp32s3/beginner/lcd-display.html) · [ESP-IDF ST7789 驱动](https://github.com/espressif/esp-idf/blob/v6.1/components/esp_lcd/src/esp_lcd_panel_st7789.c) · [本机 flush](../../main/peripherals/src/periph_lcd.c) |
| 玻璃从哪一边先亮 | ST7789V 参考手册将 MX/MY/MV 定义为列、页地址及交换控制，ML/MH 定义刷新行序和水平锁存顺序；E4h 的 GS/SCN 还涉及门极方向及起始门极。按 0x60，ML/MH 均为 0，对应控制器原生坐标的默认刷新次序。若装配和寻址符合该参考型号，原生 320 行对应横屏长轴，可优先观察左右边缘哪个先变化。立创只注明 ST7789，现有资料缺少本机玻璃绑定、变体后缀及光学时序，无法指定机壳左边或右边为起扫端。[Sitronix ST7789V v1.3，2014-03，§8.12、p.215、302–303，Newhaven Display 托管原厂手册](https://newhavendisplay.com/content/datasheets/ST7789V.pdf#page=215) |

## 同步与减轻撕裂

复核方向时统一采用立创第 9 章的摆放约定：按键侧朝上、外扩接口朝下，并在测试图标明逻辑左上角。撕裂发生在主控正改写 GRAM 而玻璃同时读出时；同一幅可见画面由前后两次更新的内容拼成。即使两者平均帧率相同，起始相位仍可能漂移。[立创横屏配置](https://wiki.lckfb.com/zh-hans/szpi-esp32s3/beginner/lcd-display.html) · [乐鑫撕裂机理](https://docs.espressif.com/projects/esp-iot-solution/en/latest/display/lcd/lcd_screen_tearing.html)

1. **原接口上的 TE 中断不可用。** ST7789V 的 35h 可开启垂直消隐或垂直加水平消隐指示，44h 可选择产生 TE 的扫描线。两者都依赖物理 TE 输出。只有取得与具体模组匹配的引脚图、确认有可接电平兼容的 TE，或更换引出 TE 的模组后，才有依据设计中断同步。即使有边沿，仍须使写入方向、起始相位和实际传输时间与扫描配合。[Sitronix §8.15、p.213、229](https://newhavendisplay.com/content/datasheets/ST7789V.pdf#page=213) · [乐鑫对内置 GRAM 的 SPI 屏防撕裂说明](https://docs.espressif.com/projects/esp-iot-solution/en/latest/display/lcd/lcd_screen_tearing.html)
2. **GPIO40 单线读回是待验证的候选。** ST7789V 四线串行模式 I 的 SDA 可双向收发，模式 II 从独立 SDO 输出。J4 没有 SDO，公开图未给出模组内的接口模式绑带。本机未配置 MISO 或 `sio_mode`；ESP-IDF 的 `sio_mode` 才能令 MOSI 兼作读线。若获得模组资料并安排后续台架验证，应先按读时钟规格和 CS 时序验证 SDA 换向与释放，用 0Bh 核对 MADCTL，再用 45h 按空读及高、低字节协议连续读取扫描线。可信记录应在多帧中推进并周期回绕；固定值、悬空值或只读一次都不足以同步。CS 经 I2C 扩展器，读结束后的 CS 翻转、排空 SPI 队列和轮询耗时也要计入。未验证前不在桌面热路径轮询。[Sitronix §7.4.3、§8.4、p.172、231–232](https://newhavendisplay.com/content/datasheets/ST7789V.pdf#page=231) · [ESP-IDF 单线收发配置](https://github.com/espressif/esp-idf/blob/v6.1/components/esp_lcd/include/esp_lcd_io_spi.h)
3. **现板可直接研究写入耗时。** 全屏 320×240×2 为 153,600 字节。以配置的单线 80 MHz 连续传像素，理论下限 **15.36 ms**；命令、复制、间隙及调度均增加耗时。仅更新 320×212 的桌面内容时下限为 **13.568 ms**。若假设玻璃为 60 Hz，一帧只有 16.67 ms；该假设既未经本机测量，也不代表消隐时长。缩小失效区域、用同一窗口连续写、在发送一段时复制下一段，均可缩短暴露于新旧图像混合的时间。主控双缓冲、DMA 完成通知、固定延时或 LVGL 的 33 ms 刷新周期都不会提供玻璃相位。[本机 flush 及诊断分支](../../main/peripherals/src/periph_lcd.c) · [乐鑫显示时序说明](https://docs.espressif.com/projects/esp-iot-solution/en/latest/display/lcd/lcd_screen_tearing.html)

另一个减少像素搬运的候选是 ST7789V 的垂直滚动定义（33h）和起始地址（37h）。它作用于面板原生行；要用于横屏翻页，须验证横屏地址映射、固定状态栏和滚动区域能否同时满足布局，并在后续刷新时正确处理环绕地址。该命令不返回扫描相位，暂不作为桌面同步方案。[Sitronix §9.1.25、§9.1.29](https://newhavendisplay.com/content/datasheets/ST7789V.pdf#page=215)

## 触摸和桌面的次要瓶颈

| 路段 | 本机实现与建议 |
|---|---|
| FT6336 到坐标缓存 | J5 的 SCL/SDA 在 GPIO2/1，共享 I2C0，设备速率 100 kHz。驱动先读触点数，有触点再读坐标；应用只取一个点。扫描任务读完、发布最新坐标并执行回调后才延时 10 ms，实际周期还含总线和调度等待。I2C 配置的 40 ms 是单次事务超时；连续三次失败会取消当前手势并等有效抬手。先分别记录读事务耗时、相邻采样间隔、错误重试和缓存覆盖数，再考虑调整频率或按下时的采样节奏。[FT6336 配置](../../main/drivers/src/drv_ft6336.c) · [芯片读点实现](../../managed_components/espressif__esp_lcd_touch_ft5x06/esp_lcd_touch_ft5x06.c) · [采样任务](../../main/peripherals/src/periph_touch.c) |
| 坐标缓存到可见动作 | LVGL 输入定时器设为 15 ms，只取最新状态；显示默认刷新周期为 33 ms，FreeRTOS tick 为 10 ms。几条时钟独立，繁忙时可以合并中间坐标，短按的两个边沿也可能落在两次消费之间。采样时间戳在 I2C 读完后生成，状态消费、刷新开始、SPI 最后完成、像素实际发光是四个不同端点。合并移动坐标时应保留按下和抬起边沿，回归熄屏唤醒、长按和滑动取消。[缓存与 LVGL 输入回调](../../main/peripherals/src/periph_touch.c) · [配置](../../sdkconfig) · [基准埋点](../../tools/ui_switch_bench.c) |
| 桌面绘制和发送 | Home 按页生成 RGB565 快照，滚动期间切换快照与网格，松手吸附目标为 95 ms。首轮缓存尚未建好时，绘制代价可能不同。日常基线路径用一块全屏 PSRAM 绘图缓冲和 5,120 字节内部 DMA 中转区；满宽每次最多 8 行，整屏 30 段，每段设窗、传输并等待回收。诊断分支已有整矩形一次设窗与分槽复制候选。建议固定相同轨迹与失效面积，分别比较冷页、热页，逐帧计绘制、复制、SPI 等待和最终矩形完成的 P50/P95；同时记录队列错误与最大连续 DMA 空间。[Home 滚动与缓存](../../main/apps/app_home/app_home.c) · [LCD 发送](../../main/peripherals/src/periph_lcd.c) |

**已有真机记录。** 同一次集成运行中，100 次模拟拖动的松手至最后一次大面积刷新完成中位数 179.404 ms，P95 为 180.109 ms。UART 同时记录 `lcd_errors=0`、`max_copy_us=4024`、`max_spi_us=25317`。后两项是各次 flush 的独立最大值，不能相加当作某一帧。该轮 `physical_sample_to_draw_max_us=0`，模拟输入绕过 FT6336，无法据此估算真实手指延迟、扫描方向或可见撕裂。[原始 UART，搜索 ui.bench 汇总及 swipe=100 至 199](../../../../backups/foreground-combined-uart.log) · [既有验收记录](05-optimization-spec.md) · [测量实现](../../tools/ui_switch_bench.c)

**后续验收建议。** 先在软件 A/B 中保留默认路径，核对窗口边缘、颜色、坐标镜像、实际达页与 DMA 回收。需要确认物理方向时，用带方向标记的黑白全屏交替图案，固定四角、背光和观察方向，结合 SPI 提交标记与两只光电探头比较对边跃迁，交换探头位置复核；使用高速相机时须控制相机滚动快门造成的假方向。再用水平及垂直移动的高对比边缘做同速正反向比较，分别记录撕裂出现率、位置和真实手指至可见变化延迟。上述均为未来验证方法，本次没有新增板级或光学测量结果。
