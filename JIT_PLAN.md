# nX‑U8 JIT 与 CPU 接线整理计划

- 基于 `stable` 分支 `9f214ed`，日期 2026‑11‑14。
- 架构分析基于读代码和 git 历史。2026‑11‑14 已完成 P0 的 Windows Release 构建、7 个机型 × 3 个负载的轨迹回归和性能采集；复现方法见 `CasioEmuMsvc/tools/headless/README.md`，结果见同目录 `BASELINE.md`。

## 1. 现状

### 1.1 三套 CPU 实现

| | nX‑U8/U16 (`CPU`) | EPS6800 (`ePSCPU`) | T4x (`T4xCore`) |
|---|---|---|---|
| 机型 | ES+、ClassWiz、CWII、5800P、TI MathPrint、SolarII | EPS6800、EPS6009、EPS9500、EPS6800_W192 | TI MultiView |
| 驱动方式 | `Chipset::Tick()` 每 tick 一条指令 | `RunFrame()` | `RunBatch()` |
| 调试器 | 没有内核侧调试，断点和单步靠 GUI 挂 `on_instruction` | 内核自带（`CoreDebug.hpp`） | 内核自带（`CoreDebug.hpp`） |
| 钩子 | `on_*` | `on_eps_*` | `on_t4x_*` |
| 锁 | `Emulator::access_mx` | 自带 `StateMutex` | 自带 `mutex` |

### 1.2 接线问题

- `Chipset` 无条件构造 `CPU` 和 `MMU`，另挂 `epscpu`、`t4x` 两个公开裸指针。`Tick`、`Reset`、`Break`、`ReloadRom`、析构里全是三路 `if`。
- `MMU::ReadCode/ReadData/WriteData` 对 EPS 机型直接转发给 `epscpu`，等于 MMU 在冒充 EPS 的内存。
- `Emulator::TimerCallback` 有三条调度路径，两个构造函数各复制了一遍线程启动代码。
- `epscpu|t4x|IsEpsFamily|HW_TI_MULTI_VIEW` 在 20 个文件里出现 317 次。
- 直接访问 `cpu.reg_*` 之类的有 95 处，分布在 GUI、插件 API、Web、外设里。

### 1.3 现有 JIT 原型

原 `CasioEmuMsvc/src/JitU8/JitU8.cpp` 没有接线：没有任何地方实例化它，只有 CMake 会编译，vcxproj 里没有。P0 已删除该文件及 CMake 引用，后续重新实现，原因：

- 用 `*(size_t*)&handler_function` 调成员函数指针。
- 在 asmjit `Compiler` 里手写 `rcx`/`rdi`。
- 没设 `impl_opcode`，而 `OP_BC`、`OP_CR_R`、PSW 类指令都要读它。
- 没处理 DSR 前缀、中断、周期计数和调试钩子。
- 跳转目标的 label 可能永远不绑定。

### 1.4 JIT 之外的执行成本

- `Chipset::Tick()`（`Chipset.cpp:1206`）每个 tick 要做时钟发生、遍历所有外设的虚函数 `Tick()`、查中断，然后才执行一条指令。
- `DBG` 在 `Config.hpp:49` 无条件开启，所以每次内存访问都查钩子，每次 BL/RT 都维护调用栈。
- 每字节读写都走 `region->read` 函数指针，且 MMU 按字节建分派表（每段 512 KiB）。BLKCON 和屏幕电源寄存器在运行中调用 `Uninitialise()`/`Initialise()` 拆装 region，把"断电"和"析构"混为一谈，内存布局随时会变。（已在 P5 前置中改为 256 字节页表、固定布局与断电门控，见下表。）
- `Register<T>` 里带一个 `std::string name`，JIT 没法按固定偏移寻址寄存器。

当前 CW 负载中 CPU 以外的成本占多数，数据见 `BASELINE.md`。这支持先整理按 tick 调度的开销，但插桩有额外成本，不能直接由耗时占比推算 JIT 提速。块执行和外设事件调度仍需分别验证时序等价与收益。

## 2. 接线为什么会变成这样

根本原因：工程从 2017 年起就是按“只有一颗 nX‑U8”来写的，后两套 CPU 是 2025–2026 年在不动这个假设的前提下加进去的。时间线来自 git 历史，因果关系是根据代码结构和注释做的推断。

1. **最初的架构把“机器”和“nX‑U8”画了等号。** 2017 年的 `Chipset` 既是机器，也是 nX‑U8 的 SoC：中断控制器、时钟发生器、待机模式、SFR 都直接写在里面，构造函数里直接 `cpu(*new CPU)`、`mmu(*new MMU)`，没有“内核”这层抽象。GUI、插件 API、外设也就直接读写 `chipset.cpu.reg_*` 和 `chipset.mmu`。
2. **机型差异一直靠 `hardware_id` 分支解决。** 早期机型都是 nX‑U8 系，差别只在外设和内存映射，`switch (hardware_id)` 一直够用（`MMU::ReadCode` 是典型）。架构完全不同的 CPU 进来时，顺手的做法还是再加一个分支。
3. **EPS6800 是“寄生”进来的。**
   - 2025 年 5–6 月先有一版 `ePSCpu.h`，老的尝试还留在 `legacy/trash/ePS6800.cpp`。
   - 2026 年 8 月换成独立的 C 内核 `EPS6800Core/`（PR #81–#83），自带 LCD、键盘、定时器和 MMIO。
   - 它本身是一台完整的机器，却没有可挂靠的机器接口，只能塞进 `Chipset` 当裸指针。
   - GUI 的内存查看器只认 `MMU`，所以让 `MMU` 转发给 `epscpu`。
   - 钩子签名里带 `casioemu::CPU&`，EPS 给不出来，于是另开一套 `on_eps_*`（`Hooks.h` 的注释写的就是这个理由）。
   - `ePSCpu.h` 开头的注释承认类名是历史遗留，保留它是为了让调试器和插件接口慢慢迁移。
4. **T4x 照着 EPS 的样子又来了一遍。** 2026 年 10 月加入 `T4xCore` 时，同一个提交抽出了 `CoreDebug.hpp`，把断点和停止原因的类型提出来共用。这只统一了数据类型，没有统一接口：`Chipset` 多了第二个裸指针，钩子多了第三套，`TimerCallback` 多了第三条调度路径。
5. **调试器的位置因此颠倒了。** nX‑U8 的断点和单步从一开始就写在 GUI 里；EPS 和 T4x 是后来的独立内核，调试逻辑写在内核里。结果最老的 CPU 反而没有内核侧调试，GUI 要对三种 CPU 写三套代码（`CodeViewer.cpp` 一个文件就有 50 处分支）。
6. **锁也是同样的原因。** EPS 和 T4x 各带一把自己的锁，外面又套着 `Emulator::access_mx`。

结论：缺的是“机器/内核”这层接口，后两套 CPU 的别扭都是在绕开这个缺口。所以 P1 先定 `ICpuCore`。

## 3. 计划表

每个阶段都能独立合并；在 P5 验证完成前，解释器一直是默认引擎。

| 阶段 | 状态 | 内容 | 产出 |
|---|---|---|---|
| P0 基线 | 已完成（本机 CW 范围） | Windows Release 桌面与 headless 构建；7 机型 × 3 负载回归；每负载 3 轮基准；差分工具及防漏测检查；删除旧 `JitU8.cpp` | 21 组基准轨迹与性能记录；其余机型按需补基线 |
| P1 统一内核接口 | 已完成（Windows 本机验证） | 三套 `ICpuCore` 适配器统一运行、复位、存档和调试入口；合并线程启动代码；MMU 移除 EPS 专用接线，保留通用内存兼容桥 | GUI/插件调用点保持兼容；21 组轨迹及三套内核接线检查通过，见 `CasioEmuMsvc/tools/headless/P1_VALIDATION.md` |
| P2 U8 内核重构 | 进行中（预解码路径已验证） | 已加入 POD 状态传输、独立解码器、按 opcode 预解码的 `switch` 路径和新旧差分；DSR 链保持同一指令边界；解码表缩减为 512 KiB。待迁移实时寄存器存储、确认性能并删除旧路径 | 旧解释器仍为默认；65,536 编码、215,304 组执行差分及 21 组真实 ROM 双引擎轨迹通过，见 `CasioEmuMsvc/tools/headless/P2_PROGRESS.md` |
| P3 事件调度 | 已完成（CWII 家族） | 外设提供 `NextEventIn()` / `Advance(n)`；U8 `Run()` 接入 `RunSlice(budget)`；HALT/STOP 空闲区间批量推进；运行中 CPU 在无事件区间成批执行，外设和时钟延后，访问非直连页时先同步到当前指令所在 tick 并结束本批；UART 主机输入改为惰性轮询 | fx-991 配对基准 13.7× / 7.3× / 4.4×（启动/输入/积分），fx-95 41× / 4.8× / 5.3×（第三项是 `int` 按键序列：fx-95/fx-82 没有积分功能，该序列在它们上面每次按 EXE 都是语法错误）；42 组调度对比逐指令一致。见 `P3_PROGRESS.md` 与 `P5_PROGRESS.md` |
| P4 U8 内核侧调试 | 已完成（Windows 本机范围） | U8 执行/内存断点、单步、步过/步出、运行到和 SP 条件下沉内核；GUI 使用共用调试接口；三套内核提供共用钩子并保留旧插件符号；调用栈按需启用 | 两种时钟模型各 321 项调试断言、21 组 ROM 回归及 42 组调度对比通过；无指令观察器时不调用逐指令 `std::function`，见 `CasioEmuMsvc/tools/headless/P4_PROGRESS.md` |
| P5 前置：固定内存布局 | 已完成（Windows 本机，7 个 CW 机型） | MMU 改为 256 字节页表，RAM/ROM 页直连宿主指针；启动后封存布局，增删/移动 region 抛 `std::logic_error`；`Peripheral::PowerOn/PowerOff` 与 `Initialise/Uninitialise` 分离，断电只禁用 region | 新增 `mmu-check`：页表与 region 归属逐字节一致、直连读写互见、运行与断电门控前后布局快照不变、封存后非法改动被拒；21 组 golden 不变。见 `CasioEmuMsvc/tools/headless/P5_PROGRESS.md` |
| P5 x86‑64 JIT | 首版可用（Windows x64，7 个 CW 机型） | 惰性 HTBR 与批内重同步加长批次；asmjit 基本块编译接入 CPU 批量循环，`--engine jit` 开关；165 种指令形式全部原生（含 DSR 前缀与 CTRL 6/7，仅 POPL/RTI/SWI 等少数系统指令回退解释器），块链接（批次内块间直接跳转）；CPU 批次内按 `TickU8` 的时刻接受 NMI/可屏蔽/软件中断；BCD 与显示 RAM 寄存器在批次内只同步所属外设（`MMURegion::sync_owner`），BCD 宏惰性推进；ROM 改写走显式 `Chipset::InvalidateCode()`（不做代码自校验） | `jit-check` 随机差分与 21 组 `engine-check` 全部一致，原有验收不变；fx-991 积分 +42%（块编译）、再 +27%（按外设同步）；新增 7 个机型都能跑的 `table` 计算负载（函数表格），按外设同步在其上 fx-991 +30%、fx-95 +45%、fx-82 +28%，见 `P5_PROGRESS.md`。插件经 `GetRom()` 裸指针改 ROM 不会触发失效，待插件 API 重构 |
| P6 优化与 AArch64 | 未开始 | 块链接、ER 寄存器缓存；a64 后端（Android、Apple Silicon，需处理 W^X） | 移动端可用 |
| P7 接线收尾 | 未开始 | GUI、插件、Web 的剩余调用点迁到接口；删除 `on_eps_*`、`on_t4x_*` 和公开裸指针 | 三套内核对外只有一套接口 |

## 4. P5 设计要点

- **协作约定**：需要批量实现指令时，按算术/逻辑、访存、分支/系统等指令组交给 subagents 并行实现，主 agent 统一接口并执行差分验收（用户 2026‑11‑14 指定）。
- **代码生成**：用 `x86::Assembler` 加固定寄存器分配（状态指针、PSW、周期预算各占一个 callee‑saved 寄存器），不用 `Compiler`。
- **编译单位**：基本块，从入口到分支或长度上限；块内回跳直接成环；热度计数达到阈值才编译。
- **标志位**：C/Z/S/OV 用 `lahf`+`seto` 转换，HC 以及 ADDC/SUBC 的 Z 链手工算；做活跃性分析，省掉用不到的标志计算。
- **内存访问**：MMU 已导出按页的直连表（`MMU::PageAt`，RAM/ROM 给宿主指针，SFR 为空），启动后封存，页表地址和宿主指针可作为常量编进代码。命中则内联读写，否则调 MMU 慢路径；慢路径会同步批量执行（`SyncCpuBatch`）并置位“本批结束”，块在该指令后退出。
- **中断与时序**：块入口扣周期预算，并检查中断挂起。`EI`、`RTI`、写 PSW 这类会设 `isMIBlocked` 的指令强制结束块。
- **失效**：`ReadCode` 只读 ROM 和 5800P 的 flash，不存在从 RAM 执行代码。需要失效的点只有 Flash 写、插件改 ROM、`ReloadRom`，以及 `remap`、`SegmentAccess` 切换。
- **回退到解释器**：单步、有指令级钩子、`CorruptByDSR` 怪癖触发时。
- **验证**：
  - 随机单指令差分 fuzz（不需要 ROM）。
  - 真 ROM 下在块边界逐块比对状态。
  - 跑数千万条指令后比对状态哈希和屏幕缓冲。

## 5. 风险

- P3 的批量执行可能改变中断延迟这类时序语义，要用指令轨迹比对来保证不变。
- 存档格式必须保持兼容。
- P4 已将 U8 调用栈改为按调试窗口、断点、活动调试请求/暂停或函数观察器的需要启用；不能补建启用跟踪之前的历史。
- 插件 ABI 不能破坏。

## 6. 待定事项

| # | 问题 | 建议 | 决定 |
|---|---|---|---|
| 1 | 阶段顺序：按上表走，还是先在现有结构上硬接一个能跑的 JIT 再回头重构 | 按上表走。JIT 的三个前提正好是接线清理的一部分；硬接的版本时序和调试部分大多要重写 | 待定 |
| 2 | `real_hardware` 机型的时序精度 | 用事件调度做到行为等价，不放宽精度 | 待定 |
| 3 | 目标平台 | 先只做 x86‑64，AArch64（主要是 Android）放 P6 | 待定 |
| 4 | 测试 ROM：仓库里没有 ROM，单元测试里写死了一个不存在的路径 | 本机 `../models` 已准备 7 个 CN CW 模型；优先 fx-991CN CW，另含 82/95/999、Sample 与 FY528A。原单元测试未改动 | CW 基线已落实；其余系列待补 |

## 7. 本机构建环境

- 子模块依赖已在本机准备，桌面和 headless 两个目标已成功编译。
- MSVC 14.44 在 `C:\BuildTools\VS2022-Mapperator`，Windows SDK 10.0.22621.0，CMake 和 Ninja 在 PATH 里。
- CI 的 Windows 构建命令：`cmake -S . -B build -A x64 -DCMAKE_BUILD_TYPE=Release -DBUILD_EXECUTABLE=ON`。
- 本机使用 Ninja、`build-rel`、`CASIOEMU_BUILD_HEADLESS_TOOLS=ON`，遇到 PDB 管理器 C1902 时用 `_CL_=/Z7`。复现脚本位于 `../build-tools/build-p0.cmd`。

## 8. 下一步与验证边界

- P1 已完成内核适配层和线程启动去重。P2 已完成预解码执行路径和差分检查，实时 POD 寄存器迁移及性能优化继续进行；解码表从 640 KiB 压缩到 512 KiB，增加字节寄存器读写路径。交替顺序的 4 轮配对基准中，当前版本积分负载约快 2.0%，启动/输入接近持平；修改前同法积分约慢 0.7%，尚不能确认稳定运行时收益，暂不切换默认。公开 `cpu`/`epscpu`/`t4x` 的 GUI/插件迁移及 MMU 通用兼容桥清理仍留在 P7，P2 的存储迁移须兼顾这部分兼容约束。
- 按用户要求推进 P3；P2 的实时存储迁移和旧解释器删除暂缓，未标记完成。P3 已实现无事件 HALT/STOP 区间的 `RunSlice`，仅在有 ROM 基线的 ClassWiz II 家族启用批量推进，保留 `--scheduler tick` 对照。运行 CPU 仍逐 tick；后续批量运行需处理 MMIO 同步和调试退出边界，不能直接越过外设事件。其他 U8 家族（含 TI）保留旧 tick，EPS/T4x 保持原调度单位。
- 每次接线改动后运行 21 组轨迹，要求指令数量、逐指令滚动哈希和序列化最终状态与 `../golden` 一致。普通回归不会自动创建缺失基准。
- 安全网现包括原解释器的 21 组 v1 基准、全部编码的新旧解码检查、合成单指令执行差分，以及 21 组真实 ROM 的双引擎 v2 轨迹。v2 每条指令的滚动哈希已补齐 CR/异常寄存器、保留 DSR、取指步长和中断屏蔽等 CPU 状态；原 v1 golden 保持不变。
- nX-U8 的现有 `SaveStateAll` 不是完整的调度状态快照。P3 已增加独立的时钟、中断、待机及外设计时状态检查，并以变化的分片长度对比两种调度路径；没有改变存档格式，也尚未实现完整机器状态恢复。headless 检查发现并修复 LCD 后台渲染线程引起的中间刷新率存档竞态，该修复仅编入验证工具，桌面/Web 渲染行为不变。
- 已覆盖 4 个 `real_hardware=true` 和 3 个模拟器时钟路径 CW 模型；合成执行差分使用全部有效编码和固定随机状态，仍与旧路径共用指令语义。尚未覆盖 ES+、CX、5800P flash、TI 的真实 ROM、完整时钟/中断时序、独立 ISA 语义验证和非 Windows 平台。新增对应改动时先补基准。

- 按用户要求推进并完成 P4 的本机实现与验证：U8 调试独立于 GUI 指令回调，两种时钟模型各 321 项断言通过；21 组原始 golden、21 组双解释器轨迹和 42 组调度对比（161,504 个检查点）保持一致。旧钩子符号保留给插件，最终删除仍留在 P7。P2/P3 的未完成项不因 P4 接入而视为完成，P5 JIT 尚未开始。

- 2026‑11‑14 按用户要求重做 MMU：页单位从 1 字节改为 256 字节，region 在启动时装入固定位置后封存；BLKCON/屏幕电源改走 `PowerOn/PowerOff`，不再拆装 region。同时完成 P3 剩余的运行中 CPU 批量执行。新增 `mmu-check`，21 组 golden、21 组双解释器、42 组调度对比及原有单元检查全部通过。真实时钟机型的批次平均约 10 条指令（受 HTBR 边沿和 MMIO 轮询限制），下一步可把 HTBR 计数改为惰性以加长批次，然后开始 P5 块编译。
