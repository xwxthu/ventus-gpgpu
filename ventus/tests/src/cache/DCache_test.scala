package play.cache

import chisel3._
import chisel3.util._
import chiseltest._
import chiseltest.simulator.{VerilatorCFlags, VerilatorFlags}
import org.scalatest.freespec.AnyFreeSpec
import L2cache.{TLBundleA_lite_custom, TLBundleD_lite_plus_custom, InclusiveCacheParameters_lite, TLBundleA_lite, TLBundleD_lite_plus, CacheParameters, InclusiveCacheMicroParameters}
import L1Cache.AtomicUnit.AtomicUnit
import L1Cache.DCache._
import L1Cache._
import L1Cache.{ MyConfig}
import top.parameters._
import config.config.Parameters
import mmu.SVParam

class DCacheWrapperTest extends AnyFreeSpec with ChiselScalatestTester {
  implicit val p: Parameters = (new MyConfig).toInstance
  
  "DCacheWrapper_test" in {
    test(new DCacheWrapperWithAtomic(
      params = InclusiveCacheParameters_lite(
        cache = CacheParameters(
          level = 2,
          ways = 8,
          sets = 32,
          l2cs = 1,
          blockBytes = dcache_BlockWords << 2,
          beatBytes = dcache_BlockWords << 2
        ),
        micro = InclusiveCacheMicroParameters(
          writeBytes = 1,
          memCycles = 40,
          portFactor = 4,
          num_warp = 32,
          num_sm = 4,
          num_sm_in_cluster = 2,
          num_cluster = 2,
          NMshrEntry = 16,
          NSets = 32,
          NInfWriteEntry = 16
        ),
        control = false,
        mmu = false
      )
    )).withAnnotations(Seq(
      VerilatorBackendAnnotation, WriteVcdAnnotation,
      // ChiselTest 6 emits the historical WData alias in the C++ test
      // driver. Verilator 5.050 names each 32-bit wide-vector word EData.
      VerilatorCFlags(Seq("-DWData=EData")),
      // A single translation unit avoids a second forced include conflicting
      // with the ChiselTest driver's generated header.
      VerilatorFlags(Seq("--output-split", "0"))
    )) { dut =>
      dut.io.coreReq.valid.poke(false.B)
      dut.io.coreRsp.ready.poke(true.B)
      dut.clock.setTimeout(60)
      dut.reset.poke(true.B)
      dut.clock.step()
      dut.reset.poke(false.B)
      dut.clock.step(5)

      // RAMOR_sameadd reads block 4, performs an atomic operation with
      // operand 6, and reads it again. The test memory starts at 2 * index.
      val expected = scala.collection.mutable.Map(0 -> 8, 1 -> 8, 3 -> 14)
      def advance(): Unit = {
        if (dut.io.coreRsp.valid.peek().litToBoolean) {
          val id = dut.io.coreRsp.bits.instrId.peek().litValue.toInt
          assert(expected.contains(id), s"unexpected or duplicate response $id")
          dut.io.coreRsp.bits.activeMask(0).expect(true.B)
          dut.io.coreRsp.bits.data(0).expect(expected.remove(id).get.U)
        }
        dut.clock.step()
      }

      val file = scala.io.Source.fromFile("ventus/txt/DCache/RAMOR_sameadd.txt")
      val lines = try file.getLines().toVector finally file.close()
      for (line <- lines) {
        if (line.trim.nonEmpty) {
          val fields = line.split(",")
          require(fields.length == 7 && fields(6) == "d0", "expected a scalar memory request")
          val req = dut.io.coreReq.bits
          req.opcode.poke(fields(4).U)
          req.param.poke(fields(5).U)
          req.instrId.poke(fields(0).U)
          val block = fields(1).U.litValue
          val setBits = req.setIdx.getWidth
          req.tag.poke((block >> setBits).U)
          req.setIdx.poke((block & ((BigInt(1) << setBits) - 1)).U)
          req.perLaneAddr(0).blockOffset.poke(fields(2).U)
          req.data(0).poke(fields(3).U)
          for (lane <- 0 until req.perLaneAddr.length) {
            req.perLaneAddr(lane).activeMask.poke((lane == 0).B)
            req.perLaneAddr(lane).wordOffset1H.poke(15.U)
          }
          dut.io.coreReq.valid.poke(true.B)
          while (!dut.io.coreReq.ready.peek().litToBoolean) advance()
        } else {
          dut.io.coreReq.valid.poke(false.B)
        }
        advance()
      }
      dut.io.coreReq.valid.poke(false.B)
      for (_ <- 0 until 30) advance()
      assert(expected.isEmpty, s"missing responses for ${expected.keys.toSeq}")
    }
  }
}
