# 缓存测试夹具的复验范围

从 GPGPU 根目录执行下面的命令。本次配置使用 Chisel 6.4.0、ChiselTest 6.0.0 与 Verilator 5.050。带通配符的测试包名需要保留引号。

```bash
./mill --no-server 'ventus[6.4.0].tests.testOnly' 'play.cache.*' \
  play.scoreboard.ScoreboardEndprgTest play.warpscheduler.WarpSchedulerBarrierMemoryTest
```

本次复验包括 11 个测试套件，共 25 项。展开期间原有的动态索引宽度告警仍会输出。通过数描述当前配置的已执行测试，不能当作无宽度告警或全集成证明。

## 旧夹具的三个配置问题

* [AtomicUnitTest](../ventus/tests/src/cache/AtomicUnit_test.scala) 启用 SPIKE_OUTPUT 时，完整的 Bundle 文字量需要同时给出 PC 和虚拟地址。两项现均有明确输入。未启用时不生成这些字段。原有两次请求、数据、掩码和反压时刻不变。
* [L1RTABTest](../ventus/tests/src/cache/Dcache_test.scala) 根据实际端口宽度分割同一个块号，确保两次请求和随后更新使用同一地址。原有的常数 0x56 无法赋给 5 位组号。
* [DCacheWrapperTest](../ventus/tests/src/cache/DCache_test.scala) 使用当前配置的完整行宽作为单拍宽度和块大小，按实际组宽拆分输入地址。原先的 64 字节块小于当前 128 字节单拍，硬件生成时即会拒绝。测试顶层现在连接性能计数使能、复位和调试元数据。[测试存储模型](../ventus/tests/src/cache/CacheTestUtil.scala) 在复位释放后的首个周期初始化，避免依赖复位前的寄存器值。

前两项用于检查原有操作序列可被接受并执行，不单独核验所有响应值。第三项读取 [RAMOR_sameadd.txt](../ventus/txt/DCache/RAMOR_sameadd.txt) 中的三个标量请求。第 4 块初值为 8，对操作数 6 执行原子操作。三个应答按指令号 0、1、3 分别检查通道 0 的有效位及值 8、8、14，并拒绝重复或缺失应答。

## 仿真器兼容

DCache 包装器使用 Verilator 生成测试模型。ChiselTest 6 的 C++ 驱动沿用 WData 类型名，当前版本的 Verilator 用 EData 表示对应的 32 位字。测试单独给出 C++ 名称映射，并以 `--output-split 0` 避免生成头文件与预编译头文件的强制包含顺序冲突。设置仅用于这一测试。整机构建、GVM 统计与正式工作负载不读取这些测试源码。
