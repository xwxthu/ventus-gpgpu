# ENDPRG 的记分牌约束

本改动位于 [scoreboard.scala](../ventus/src/pipeline/scoreboard.scala)。它改变线程束结束指令的发射条件，影响实际执行时序。GVM 在旧结果跨越槽位复用时保存派发身份的逻辑保留在 [独立的检查器版本](../sim-verilator/gvm_coverage.md)中。比较硬件干预时，两个版本均应开启相同的检查项。

## 问题和约束

线程束在同一物理槽位先后运行时，寄存器基址会随分配改变。旧向量加载若在重新分配后才写回，写端口可能使用新基址。保留旧派发号可以找回待检查的结果，对写端口寻址没有影响。

[译码器](../ventus/src/pipeline/DecodeUnit.scala)将 ENDPRG 表为同时置位的 `barrier` 和 `simt_stack_op`。记分牌按物理线程束记录待写目的号。对 ENDPRG，出现以下任一情况时额外置位延迟信号。

* 向量寄存器 v0 到 v255 有待写结果。
* 标量寄存器 x1 到 x255 有待写结果。x0 的结果被丢弃。
* [LSU](../ventus/src/pipeline/LSU.scala) 中该线程束的请求计数尚未清空。

[流水线](../ventus/src/pipeline/pipe.scala)将记分牌延迟信号送入[线程束调度器](../ventus/src/pipeline/warp_schedule.scala)，在指令缓冲区出口阻止发射。检查使用寄存器的当前状态，最后一项写回在时钟沿清除忙位后，下一拍方可解除这一约束。已有源寄存器、同址写、屏障和操作数收集等延迟条件继续有效。普通屏障仍由调度器单独检查访存状态。

这项约束依赖发射与写回握手准确归属于本线程束、同号重写受到原有记分牌限制，以及 LSU 请求计数准确。它不提供独立的内存可见性判据。永久缺少完成事件时，ENDPRG 会持续等待，仍需以进度和在途事件判断原因。

## 复验

从 GPGPU 仓库根目录执行。保留相同测试文件，将记分牌退回 `65b876e` 时，前两项 ENDPRG 测试应能区分旧实现。第三项及两个原有的调度器测试均应通过。正式运行时请另取干净目录作为旧实现。

```bash
./mill --no-server 'ventus[6.4.0].tests.testOnly' \
  play.scoreboard.ScoreboardEndprgTest play.warpscheduler.WarpSchedulerBarrierMemoryTest
```

[端口测试](../ventus/tests/src/pipeline/ScoreboardEndprg_test.scala)遍历两个寄存器文件的全部逻辑目的号，检查同号独立、末次写回时间、LSU 忙闲、非结束指令以及既有读相关性。调度器测试直接给出调度器输入，不经过前级记分牌，因此两组测试的观测边界不同。

[形式检查脚本](../sim-verilator/tests/check_scoreboard.py)接收两个已生成的整机 FIRRTL 文件和一个尚不存在的输出目录。先将两版源码分别生成整机 GVM 模型。下例中 `old` 和 `new` 是两次独立构建的 GPGPU 根目录，`work` 为外部实验目录。运行环境为 Python 3.11、firtool 1.62.0、Yosys 0.33 和 ABC。

```bash
check=sim-verilator/tests/check_scoreboard.py
sim=sim-verilator/build/generated/gvm/verilog-out/GPGPU_SimTop.fir
python3 -B "$check" "$old/$sim" "$new/$sim" "$work/withcache"
sim=sim-verilator-nocache/build/generated/gvm/verilog-out/GPGPU_top_nocache.fir
python3 -B "$check" "$old/$sim" "$new/$sim" "$work/nocache"
```

## 形式检查的范围

脚本提取单个 Scoreboard 模块，按本配置的同步复位把孤立模块无法推断的 Reset 声明具体化为一位信号。它用 firtool 重新生成无局部变量的 SystemVerilog，再用 Yosys 暴露两版触发器的时钟、数据输入和当前状态。脚本按当前生成器的内部名称对应六组状态，名称或位宽不符时终止。两版共享任意二值输入和当前状态。SAT 求解器检验以下条件能否被违反。

1. 两版所有时钟和下一状态均一致。
2. 两个寄存器文件的下一状态符合按目的号置位、按写回号清除的独立方程。复位时清零，清除优先，标量检查排除 x0。
3. 新延迟信号等于旧延迟信号与 ENDPRG 附加等待条件的逻辑或。

`proof.log` 中的无反例结论针对上述一步关系。另行求解只剩标量、只剩向量及只剩 LSU 时独立触发新增等待的可满足输入，写入三个 `only_*.json`。这些赋值没有施加指令流可达性约束。结论不能直接外推到整机的所有调度与进展性质。

`result.json` 汇总输入摘要、求解结论和单模块通用六输入查找表映射。两版均使用 `synth -noabc`、`abc -lut 6` 和 `ltp -noff`。综合器会删除恒定或不用的状态位。组合逻辑层数不包含布线延迟，查找表数量也不代表整机面积。两类缓存使用相同的记分牌逻辑，不应当作两个独立设计样本。
