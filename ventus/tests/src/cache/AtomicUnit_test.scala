package play.cache

import chisel3._
import chisel3.experimental.BundleLiterals.AddBundleLiteralConstructor
import chisel3.util._
import chiseltest._
import org.scalatest.freespec.AnyFreeSpec
import top.parameters._
import L1Cache.DCache._
import L1Cache.AtomicUnit.AtomicUnit
import L1Cache.{ MyConfig,  RVGParameters }
import L2cache._
import chiseltest.{ChiselScalatestTester, WriteVcdAnnotation}
import config.config.Parameters

class AtomicUnitTest extends AnyFreeSpec with ChiselScalatestTester {
  implicit val p = Parameters.empty
  val params = InclusiveCacheParameters_lite(CacheParameters(2,l2cache_NSets,l2cache_NWays,num_l2cache,blockBytes=(l2cache_BlockWords<<2),beatBytes=(l2cache_BlockWords<<2)),InclusiveCacheMicroParameters(l2cache_writeBytes,l2cache_memCycles,l2cache_portFactor,num_warp,num_sm,num_sm_in_cluster,num_cluster,dcache_MshrEntry,dcache_NSets,atuns_NInfWriteEntry),false, MMU_ENABLED)
  val param = (new MyConfig).toInstance
  
  "AtomicUnit atomic Operations" in {
    test(new AtomicWrapper(params)(param)).withAnnotations(Seq(WriteVcdAnnotation)) { dut =>
      dut.io.L12ATUmemReq.initSource().setSourceClock(dut.clock)
      dut.io.ATU2L1memRsp.ready.poke(true.B)

      def request(op: Int, param: Int, data: Int, source: Int): TLBundleA_lite = {
        type Field = TLBundleA_lite => (Data, Data)
        val fields = Seq[Field](
          _.opcode -> op.U, _.param -> param.U, _.size -> 0.U,
          _.address -> "h10".U, _.data -> data.U, _.mask -> 15.U, _.source -> source.U
        )
        val metadata = if (SPIKE_OUTPUT) Seq[Field](
          _.spike_info.get.pc -> 0.U, _.spike_info.get.vaddr -> "h10".U
        ) else Seq.empty[Field]
        new TLBundleA_lite(params).Lit((fields ++ metadata): _*)
      }

      dut.io.L12ATUmemReq.enqueue(request(op = 2, param = 4, data = 4, source = 1))
      dut.clock.step()
      dut.io.ATU2L1memRsp.ready.poke(false.B)
      dut.io.L12ATUmemReq.enqueue(request(op = 1, param = 0, data = 8, source = 6))
      dut.clock.step()
      dut.io.ATU2L1memRsp.ready.poke(true.B)
      dut.clock.step(11)
    }
  }
}
