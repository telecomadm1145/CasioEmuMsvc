# P1 内核接线验证（2026-11-14）

P1 已完成 Windows Release 本机验证。三套现有引擎通过 `ICpuCore` 适配，仍使用原来的解释器、时钟与外设执行顺序。

## 改动

- `Chipset::Core()` 提供运行预算、复位、Break、存档、调试和内存入口。EPS/T4x 的适配器拥有原内核；公开裸指针暂作为 GUI/插件兼容别名保留。
- `Emulator::TimerCallback()` 统一调用 `Chipset::Run(budget)`；两个构造函数共用 `StartWorker()`。保留各引擎原有的启动复位顺序、暂停行为和余数处理。
- 预算单位分别是 U8 chipset tick、EPS 源时钟周期和 T4x 微秒；EPS 每 4000 周期一帧，T4x 每 1000 微秒执行 3001 条指令。没有引入 P3 的块执行或事件调度。
- `Debug()` 沿用 `CoreDebug.hpp` 的停止原因与断点类型。U8 明确返回不支持内核执行调试，留待 P4；EPS/T4x 转接现有调试器。
- MMU 移除了 EPS 头文件、硬件编号和直接内核转发。为保持 P1 不修改 GUI/插件调用点，暂保留 `ICpuMemory` 通用兼容桥；P7 迁移旧客户端后可以删除该桥。U8 的总线实现不依赖 EPS。
- 存档字节布局、外设保存顺序、TI MathPrint 前缀和 TI 加载失败回滚规则保持不变。
- CMake 与 Visual Studio 项目均登记新源文件；本次实际构建使用 CMake/Ninja。

## 验证

从仓库根目录运行（命令中的机型目录是本机测试资源）：

```powershell
& ..\build-tools\build-p0.cmd
build-rel/CasioEmuMsvc/cemu_headless.exe core-check '../models/fx-991CN CW' '../build-tools/p1-synthetic'
build-rel/CasioEmuMsvc/cemu_headless.exe core-check '../models/fx-95CN CW' '../build-tools/p1-synthetic'
python CasioEmuMsvc/tools/headless/regress.py --tool build-rel/CasioEmuMsvc/cemu_headless.exe --models ../models --golden ../golden --out ../traces-p1
python -m unittest discover -s CasioEmuMsvc/tools/headless -p test_regress.py -v
```

- 桌面程序与 headless 工具构建成功。
- 原有 7 个 CW 模型 × 3 个负载的 21 组轨迹全部通过，没有更新 golden。指令数、逐指令滚动哈希、周期检查点及最终序列化状态与 P0 相同。
- `core-check` 比较 U8 分散预算与逐 tick 执行；包含真实时钟和模拟器时钟模型。
- 对四种 EPS 变体分别检查传统计时和独立计时模式，共 8 组。用合成 NOP ROM 对比原内核直接执行与适配器执行，比较完整快照与分数时钟余数。
- T4x 合成 ROM 检查预算、毫秒余数和指令数，与原内核直接执行比较。EPS/T4x 还检查暂停、单步、执行断点、内存断点配置、Break、有效/无效 ROM 重载和 TimerCallback 预算。
- 检查三套引擎的存档往返；EPS/T4x 检查截断存档拒绝及状态保持；检查 EPS 旧 MMU 兼容桥、代码字节地址到字地址的换算。
- Python 回归工具的 4 项测试通过；`git diff --check` 通过。

fx-991CN CW 的三个负载另各运行 3 轮。中位数如下，仅用于检查明显性能退化；不同时间的本机结果不构成加速结论。

| 负载 | P0 Mtick/s | P1 Mtick/s | P1 MIPS |
|---|---:|---:|---:|
| boot | 35.96 | 35.90 | 1.31 |
| type | 30.29 | 32.20 | 4.00 |
| int | 26.87 | 27.70 | 5.54 |

本机原始日志在 `../build-tools/build-p1.log`、`core-check-p1.log`、`core-check-p1-sample.log`、`regress-p1.log` 和 `benchmark-p1.json`。

## 边界

EPS/T4x 使用合成指令测试接线，尚未覆盖真实固件操作、全部指令或所有中断/休眠路径。TI MathPrint、ES+、5800P、SolarII 的真实 ROM，以及非 Windows 平台尚未验证。存档仍沿用旧实现的不完整 U8 调度快照，补齐工作保留在 P2/P3。
