# GVM 动态指令覆盖统计

适用于 `gvm-with-cache` 和 `gvm-no-cache`。一条统计记录覆盖一个 GVM 实例的生命周期，可能包含多个 kernel。记录单位为一个 warp 的一条动态指令。不同 lane、重复出现的 PC、扩展前缀和 barrier 重试分别按下文处理。

## 启用和读取

重新构建并选用对应的 GVM 库后，在启动进程前设置环境变量。示例中的函数接收测例可执行文件及其参数。

```bash
run_metered() {
    local run_dir
    run_dir=$(mktemp -d "$PWD/gvm-run.XXXXXXXX") || return 1
    printf 'GVM coverage file %s\n' "$run_dir/coverage.jsonl"
    VENTUS_GVM_COVERAGE="$run_dir/coverage.jsonl" "$@"
}
```

未设置或值为空时关闭。每个 GVM 实例在创建时读取一次变量。开启后分配固定 128 个桶，按操作码低 7 位直接索引，每个桶使用 64 位计数。内存用量与运行指令总数无关。退休、比较、REF 步进等原有路径增加了开关检查，关闭时不会分配计数桶、扫描结束 warp 或进行统计文件读写。开启时仅在导出阶段序列化 JSON。

输出文件采用追加模式，建议使用绝对路径并给每个进程或用例单独分配新文件，先创建父目录。每个实例至多写一行 JSON。文件打开或写入失败会在标准错误输出 `GVM coverage` 诊断，保留原仿真退出行为。采集器应检查文件存在性、JSON 有效性、行数、`event`、仿真退出码和原日志。

## 字段与统计口径

`schema` 为 `ventus.gvm.coverage`，`version` 为 1。`backend` 标识构建时的后端，`pid` 标识创建实例的进程。快照 fork 出来的子进程不会重复导出父进程计数。

| 顶层字段 | 含义 |
| --- | --- |
| `dispatch_events` | 进入派发处理循环并完成分类的事件总数，等于 `totals.tracked + endprg + no_warp + duplicate_dispatch` |
| `endprg`、`no_warp`、`duplicate_dispatch` | 未入 ROB 的三类派发。前者特指已移除 warp 的 ENDPRG，第二类是其余无活动 warp 的派发，第三类是同一 warp 的重复 ID |
| `retire_batches` | 至少实际退休一条指令的每 warp 批次。一次批次跨 barrier 两阶段仍记一次，只等待并重试的批次记零次 |
| `barrier_retries` | 进入第二阶段重试的次数，含重试后仍等待的情况 |
| `ref_calls`、`ref_executed` | REF 返回次数及其中 `insn_executed` 非零的次数，含扩展前缀和重试 |
| `pc_checks`、`pc_mismatches` | 主步进及 barrier 重试前的 PC 核对次数与失配次数。扩展前缀不单独核对 |
| `ref_no_result` | 需要逐条比较，但 REF 没有返回 XREG/VREG 结果的次数。DUT 有标量写回或向量掩码非空时记为类型失配，DUT 向量掩码为空时记入 unknown |
| `fp_repair_calls` | 浮点容差路径调用 REF 向量修复接口的次数，计一次接口调用，不区分 lane 或返回码 |
| `totals`、`by_opcode` | 所有已入 ROB 指令合计和非空桶。桶的 JSON 键为十进制字符串 `str(insn & 0x7f)`，例如 0x57 对应 `"87"`。同一操作码可对应多个助记符 |

每个桶与 `totals` 具有相同的字段。只在加入 ROB、实际退休和比较得出终态时分别计数。相同 PC 的多次派发单独计数，多个 lane 同时报错只记一次比较失败，一条扩展指令只计一个 ROB 条目。

| 桶内字段 | 含义 |
| --- | --- |
| `tracked`、`rgis` | 实际入 ROB 的动态指令数，及其中影响退休边界的指令数 |
| `pics` | 应用本后端特例后实际进入逐条比较队列的指令数 |
| `skipped` | 未进入上述队列的指令，包括 `skipped_x0`、`skipped_mstatus` 和 `skipped_other`，按此顺序互斥分类 |
| `passed`、`failed` | 在 `doSingleInsnCmp` 中实际得到 1 和 −1 的次数。未入队指令的预设 1 不计入通过 |
| `compared`、`unknown`、`pending` | 通过与失败之和、无法给出比较结论的终态（当前 −2）、尚无终态的已选指令 |
| `retired`、`unretired` | 按 `retired=true` 的实际置位计数，及未退休的指令数。已退休向量仍可能等待 DUT 写回 |
| `discarded_pending`、`discarded_unretired` | ENDPRG 移除 warp 时仍等待比较、仍未退休的指令数。分别是 `pending`、`unretired` 的子集，二者可能重叠 |

```text
tracked = rgis + 非 RGIS 指令数
tracked = retired + unretired = pics + skipped
skipped = skipped_x0 + skipped_mstatus + skipped_other
pics = compared + unknown + pending
compared = passed + failed
```

建议报告实际比较覆盖率 `compared / tracked`、PICS 完成率 `compared / pics`、退休率 `retired / tracked`，同时保留计数分子和分母。分母为零时记为空值。跨实例先合并计数再求比值。若分析所有派发事件，可另报 `tracked / dispatch_events`。失配也表示比较动作已执行，评估正确性需另看 `failed` 和错误日志。

## 导出时机与局限

- `event=finish` 表示仿真器收尾，仍可能有比较失败或未完成。其他常规收尾标记为 `sim_error`、`timeout` 或 `interrupted`。未显式销毁的实例可由退出清理回调标为 `process_exit`，单独销毁计数器可标为 `destroyed`。
- `setFatalMismatch` 在调用 `abort()` 前导出 `fatal_mismatch` 和原始错误文本 `detail`。Core 内现有断言触发前导出 `internal_assert`，编译时通过 `NDEBUG` 关闭断言则不触发该路径。未安装新信号处理器。进程被 SIGKILL、段错误、Core 以外的断言或断电强制终止时，文件可能缺失或不完整。
- 两个后端的标量表均包含 ORI、ANDI。对 mstatus 读回，比较 RTL 可写位 MIE、MPIE 和目的寄存器号，同时单独验证其余 DUT 位符合 CSR.scala 的常量（MPP=3，其余为零）。报告 mstatus_checks 与 mstatus_raw_differences，保留不同平台拥有的状态差异。该策略仅适用于当前配置。
- 退休统计只表示通过软件 ROB 边界。VREG 检查逻辑目的号、掩码与活动 lane。双方均无有效写回时记录 unknown，若一侧报告有效写回而另一侧没有，则报告失配。
- 本指标描述给定工作负载中的动态检查行为，不能据此推算整个 ISA 覆盖率或硬件故障检出率。

## 轻量回归

从 gpgpu 仓库根目录运行以下命令，依赖系统 C++20、libspdlog、libfmt、nlohmann-json 和相邻的 spike/gvmref 头文件。测试使用真实 GVM 两套 C++ Core 和脚本化 REF 响应，通过 DPI 全局缓冲注入合成事件，无需编译整个 RTL。

```bash
python3 sim-verilator/tests/test_gvm_coverage.py -v
GVM_TEST_CXXFLAGS='-O1 -g0 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -no-pie' \
  python3 sim-verilator/tests/test_gvm_coverage.py -v
```

若使用独立克隆，可令 `GVM_REF_INCLUDE_DIR` 指向 ventus-env 的 `spike/gvmref` 目录。无缓存 Core 本身仍采用原有的相对头文件路径。

## 浮点判据

比较与同步使用 gvm_compare.hpp 中的同一判据。位型完全相同时通过。位型不同的非有限数、符号不同的两个零会报告差异。其他有限数按绝对和相对容差判断。对 NaN 载荷和带符号零的严格比较属于本实验的选择，并不表示所有 ISA 都要求这些位相同。两个阈值沿用原实现。

## 可选标量 SW 比对

在进程启动前设置 `VENTUS_GVM_STORE=1` 选用此项，首次读取后缓存。默认沿用原有寄存器与屏障策略。需要启用 GVM 和指令跟踪的新版 RTL，以及开启提交日志且导出 `gvmref_get_last_store` 的 Spike 库。关闭检查时可继续使用旧库。开启后缺失符号会触发 `fatal_mismatch`。仅更新 C++、沿用旧版生成 RTL 时，收不到 LSU 请求，运行结果不完整。

- 选择对齐的 RV32 标量 SW 编码 `(insn & 0x707f) == 0x2023`。DUT 仅采样 LSU 的 DCache 或共享内存请求握手，按 SM、硬件 warp、派发号、PC 和指令字匹配。反压期间不采样。精确检查写使能、仅 lane 0 有效、字地址、4 字节掩码和 32 位数据。Spike 的地址和数据来自本 warp 当步的 MMU 写日志，必须恰有一条对齐的四字节写入。其余情况均记为比较失败。
- SW 同时计入 RGIS 和 PICS。握手到达才能退休，按程序序步进 Spike 后立即读取对应提交日志。ENDPRG 已派发但仍有 SW 待比较时保留 warp，直至该队列清空。缺失请求可阻止后续退休。
- 设置 `VENTUS_GVM_COVERAGE` 后，JSONL 额外导出 `store_enabled`、`store_selected`、`store_compared`、`store_failed`、`store_pending` 和 `store_protocol_errors`。`store_pending = store_selected - store_compared`。失败数属于已比较数。身份不匹配、重复、无对应 SW 和异类完成事件单列协议错误。正常收尾仍未核验完毕时输出 `GVM ERROR[STORE_PENDING]`。判定完整通过需检查待比较数、失败数、协议错误数都为零，并核对选择数符合工作负载预期。单条失配沿用原先记录错误后继续的行为。
- 范围仅到 LSU 的请求边界。地址依据实际请求的字偏移拼接，丢弃了原有效地址低两位。共享内存按当前 LDS 基址和索引恢复。未覆盖未对齐访问、字节或半字 Store、向量写、原子指令、缓存内部更新、最终可见性或独立的目标端口校验。
- 关闭时仍有随 GVM 生成的探针、对 SW 的 DPI 调用与空容器开销，关闭的 C++ 回调立即返回。没有为每条非 SW 指令分配数据记录。

## 可选终止边界及向量统计

`VENTUS_GVM_DRAIN=1` 将 ENDPRG 作为停止接收本线程束新记录的边界。默认关闭，以便独立复验旧行为。与 Store 开关相互独立，在未启用覆盖输出时也能生效。测试范围限定在每拍每硬件线程束至多派发一条指令、序号连续且不回绕的版本。

收到 ENDPRG 后，已有 ROB 仍可接收该拍或后续拍的写回与 Store 请求。前缀扫描碰到未完成的 RGIS 或屏障时继续遵守原约束。只有正常扫描至末尾时，额外纳入没有下一条 RGIS 的剩余后缀。在每条记录都已退休且比较有终态或已跳过后，才释放线程束与映射。ENDPRG 本身不入 ROB，不宣称检查其效果。此机制处理的是结束时的信息丢失，不能替代内存完成确认或死锁检测。

| 新增字段 | 单位与含义 |
| --- | --- |
| `drain_enabled` | 进程是否启用终止边界 |
| `drain_started`、`drain_completed`、`drain_pending` | 首次收到有效 ENDPRG 的线程束、完成释放的线程束、前两者之差 |
| `drain_retired` | 从 ENDPRG 所在拍起才退休的指令，包含原本会等待的 SW，不能直接当作新增比较数 |
| `vreg_active_lanes` | 两端均就绪且 DUT 为向量写回的已选指令中，DUT 掩码为真的线程数之和 |
| `vreg_compared_lanes`、`vreg_failed_lanes` | 两端类型、目的号和掩码均一致时实际核对的数值对及其中不满足判据的数量 |
| `vreg_repaired_lanes` | 容差内同步前确实存在位差异的活动线程数。已同步的值仍参加逐项比较 |

完成不保证通过。须同时核对失败数、未知数、跳过数、未退休与待比较计数、PC、Store 及错误日志。只要尚有活动线程束，正常退出时另发出 `GVM WARN[DRAIN_PENDING]`。未收到 ENDPRG 的线程束也会发出此警告，但不在 `drain_started` 分母。若硬件先行复用槽位，按下节的条件保留旧线程束的未决结果。测试覆盖末尾向量、迟到写回、同拍 ENDPRG 和标量写回、槽位复用、缺失事件及多个错误 lane 仅计一次指令失败。

## 标量加载和旧线程束的向量结果

R8 使两后端的 RV32 标量加载使用同一份门控与逐条比较表，按 `funct3` 精确选择 LB、LH、LW、LBU、LHU。写 x0 时仍要求完成事件，跳过值比较。仅补充寄存器结果，不直接比对读请求地址。错误的读地址若碰巧读到相同值，仍可能漏检。

R9 在启用终止边界且硬件槽位重新分配时，检查旧线程束已收到 ENDPRG、全部条目已退休且无待核验存储。只对仍在等待向量写回且已有参考结果的条目，按 SM、物理槽位及 32 位派发号保存原软件身份。该计数器位于 `ventus/src/pipeline/ibuffer.scala`，槽位重新分配不清零。后续回调须符合原 PC、指令字、目的号、掩码和值。新派发号与旧未决项冲突、重复分配活跃软件身份或存在未退休条目时终止。旧线程束退出不能删除新映射。该机制不处理同一在途窗口内的计数回绕，也不能保证晚到的物理写入对后代无害。

`overlap_reuses` 是旧结果仍未收齐时的槽位复用数，`late_vreg_expected` 是跨越该边界的向量写回数，`late_vreg_received` 是随后收到并核对身份的对应回调数。正常关闭须检查后两项相等。值比较是否成功另查 `failed`、`vreg_failed_lanes` 和失配日志。旧线程束的合法写回仍可能改变新分配后的寄存器初值，须保留原始比较结果。

## 线程坐标与短线程束

`CSRRSV` 只对地址 0x80d 至 0x813 纳入 PICS。对应全局三维、全局线性与局部三维坐标。当前 RTL 的 `CSR.scala` 为该向量端口固定置位全部 32 个写掩码位。硬件派发的工作线程数 $w$ 可以小于物理宽度，`GPGPU_top.scala` 及无缓存顶层把请求中的线程束宽度送入 CTA 探针。Spike 以向量长度为界读取各线程的向量 CSR。控制程序先独立要求硬件掩码 32 位全为 1，再把有效范围限制到本线程束前 $w$ 项，在该范围内严格比较目的号、参考掩码与整数数据。不按两个掩码的交集选择，不将该规则应用于其他向量指令。输入宽度须在 1 到 32 之间。

覆盖字段 `coordinate_csrs` 是进入该向量判据的次数，`coordinate_padding` 是物理宽度与实际宽度之差的累计值，`coordinate_mask_errors` 是不满足硬件常量约束的次数。活动线程分母也限定到实际线程束宽度。当前判据针对表列地址、当前接口及正常向量长度设置。若在分歧路径上执行手写 CSR 序列，需另核查参考端 SIMT 掩码与指令写入范围的一致性。

## 反汇编表缓存

`VENTUS_GVM_DISASM_CACHE=1` 开启仅用于退休日志的 256 项直接映射缓存。每项保存完整指令字和常量助记符指针，空项指针为零。散列碰撞回到全表扫描，命中时复用首次无歧义扫描得到的助记符。控制与比较沿用独立的原始译码路径。关闭开关后仍保留实例内的固定数组。统计开启后可读 `disasm_hits` 和 `disasm_scans`，两者之和等于本实例尝试记录的指令数。若发生屏障重试，这个数可能大于实际退休数。缓存命中率不能直接解释为仿真加速比。
