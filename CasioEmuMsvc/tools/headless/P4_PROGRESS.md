# P4：U8 内核侧调试

日期：2026-11-14。实现与 Windows 本机验证范围如下；默认 CPU 引擎仍为 Reference。

## 实现

- 新增 `U8Debug`，由 CPU 持有，通过 `Core().Debug()` 返回。执行断点、单步、步过、步出、运行到、内存断点和 U8 SP 条件均在内核处理，不再依赖 CodeViewer 的逐指令回调。
- `ICpuDebug` 补齐 PC、自由运行、内存断点版本和命中记录查询。GUI 执行控制与内存断点配置对三套 CPU 使用同一接口；EPS/T4x 保持原有原生调试语义。
- 两条 U8 解释器共用指令前后边界。执行断点在取指前检查；与 `Fetch()` 一样先规范化 CSR/PC。继续运行只跳过刚停下的当前执行断点一次，显式单步也可执行当前断点处的指令。
- 一条指令包含整个 DSR 前缀链及长立即数。步过由实际执行的 BL 通知返回地址，覆盖立即数 BL、寄存器 BL 和 DSR:BL；返回时同时校验 PC、SP 和异常级别，避免在递归或中断中提前停止。步出要求已有有效的跟踪帧；没有帧或帧被标为跳转时返回失败。
- 内存断点支持读/写、启停、数据与掩码比较、跳过次数、累计命中及只记录模式。内存地址为应用 DSR 后、硬件映射前的逻辑字节地址。读断点观察实际返回值；写断点观察 CPU 尝试写入的值，包括被插件钩子拦截的写入。暂停发生在整条指令完成后，多字节访存不会被拆开。
- 内核命中历史上限为 4,096 条，保留首个触发暂停的访问。编辑配置保留命中计数。调试内存访问默认 `software=false`；指令完成钩子和命中观察器中的检查不会被记作 CPU 访存。
- 调试调用栈按 Code/Watch 窗口、已配置断点、调试运行请求/暂停状态或函数钩子的需要启用。关闭观察时不维护栈，也不取得栈锁。POP 返回跟踪使用刚弹出的值，取消旧逻辑为验证返回地址而重复发起的客体内存读取。
- 无断点/调试命令时跳过执行断点容器检查；没有指令钩子时不构造事件、不调用 `std::function`。仍保留轻量的分支及指令计数，不把这描述为已实现 JIT。

## 共用钩子与兼容

`on_core_instruction`、`on_core_memory_read`、`on_core_memory_write` 和 `on_core_function` 以 `Chipset&` 为发送者，供三套内核共用。AddressWindow、内存编辑器和调用记录已接入共用入口。函数观察器支持订阅/取消订阅，调用记录仅在录制期间订阅。

原 `on_instruction`、`on_memory_*`、`on_eps_*`、`on_t4x_*` 符号保留，插件可继续使用；原事件结构和公开寄存器存储布局不变。最终删除旧符号及其余 GUI/插件/Web 架构分支仍属于 P7。U8 的内存命中观察器仅在命中已配置的断点时向 GUI 捕获寄存器和调用栈，不对每次访存调用 GUI。

PC/执行断点仍使用各架构的原生单位：U8 为字节，EPS/T4x 为字。内存地址映射也保持各内核原样。EPS 原有的指令后断点检查顺序保留，不将其改成 U8/T4x 的取指前检查。

调试运行请求、停止信息及命中历史不写入旧存档。复位和加载清除瞬态调试状态，保留断点配置；步进指令内部触发复位时，在该指令完成后以 Break 原因暂停。调用栈不能补建启用跟踪前的历史，也不是完整的硬件栈展开器。

## 验证

- Windows Release：桌面和 headless 两个目标构建成功。
- `debug-check`：fx-991CN CW（真实时钟）和 fx-95CN CW（模拟器时钟）各通过 321 项断言，均覆盖 Reference/Predecoded 两条解释器。包含无 GUI 的步入/步出及指令内复位、DSR 链、长立即数、PC/CSR 规范化、断点续跑、跳过计数、自由运行、嵌套调用、寄存器 BL、POP PC、异常级别、读写及多字节内存断点、历史上限、真实 MMU/DSR/钩子覆盖，以及两种调度器的准确停止预算。
- `core-check`：U8、4 种 EPS 变体的两种定时模式及 T4x 通过；增加了 EPS/T4x 共用指令钩子只触发一次并暂停、T4x 共用写钩子拦截写入的检查。
- `u8-check`：65,536 个编码及 215,304 组执行差分通过。
- `schedule-unit`：上述两种时钟模型各通过 158 个边界案例。
- 7 机型 × 3 负载：21 组原始 golden、21 组双解释器全状态轨迹，以及 42 组调度对比（共 161,504 个检查点）全部通过。结果见本机 `../build-tools/regress-p4-final.log`；原有 golden 不更新。
- Python 工具的 11 个单元测试通过。

```powershell
../build-tools/build-p0.cmd
build-rel/CasioEmuMsvc/cemu_headless.exe debug-check '../models/fx-991CN CW'
build-rel/CasioEmuMsvc/cemu_headless.exe debug-check '../models/fx-95CN CW'
build-rel/CasioEmuMsvc/cemu_headless.exe core-check '../models/fx-991CN CW' '../build-tools/p4-synthetic'
build-rel/CasioEmuMsvc/cemu_headless.exe u8-check '../models/fx-991CN CW'
python CasioEmuMsvc/tools/headless/regress.py --tool build-rel/CasioEmuMsvc/cemu_headless.exe --models ../models --golden ../golden --out ../traces-p4-final --compare-engines --compare-schedulers
python -m unittest discover -s CasioEmuMsvc/tools/headless -p 'test_*.py' -v
```

没有为 P4 宣称新的性能倍数；P3 的配对基准只适用于当时的同一二进制。桌面 GUI 接线经过编译验证，停止语义通过 headless 调用真实内核接口验证，未声称完成 GUI 人工交互测试或非 Windows 平台验证。其他 U8 家族的真实 ROM 基线、P2 实时 POD 存储迁移、P3 运行 CPU 期间的批量执行和 P5 JIT 仍待后续推进。
