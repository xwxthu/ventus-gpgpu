package play.scoreboard

import chisel3._
import chiseltest._
import org.scalatest.freespec.AnyFreeSpec
import pipeline.Scoreboard
import top.parameters.{regidx_width, regext_width}

// Drive a single physical warp. Other instruction fields and unrelated ports
// stay inactive. The same destination can be pending in both register files.
class ScoreboardEndprgHarness extends Module {
  val width = regidx_width + regext_width
  val io = IO(new Bundle {
    val barrier = Input(Bool())
    val stackOp = Input(Bool())
    val lsuIdle = Input(Bool())
    val issue = Input(Bool())
    val vector = Input(Bool())
    val dest = Input(UInt(width.W))
    val wbX = Input(Bool())
    val wbV = Input(Bool())
    val wbDest = Input(UInt(width.W))
    val sourceV = Input(Bool())
    val delay = Output(Bool())
  })

  val sb = Module(new Scoreboard)
  sb.io.ibuffer_if_ctrl := 0.U.asTypeOf(sb.io.ibuffer_if_ctrl)
  sb.io.ibuffer_if_ctrl.barrier := io.barrier
  sb.io.ibuffer_if_ctrl.simt_stack_op := io.stackOp
  sb.io.ibuffer_if_ctrl.sel_alu1 := Mux(io.sourceV, pipeline.IDecode.A1_VRS1, pipeline.IDecode.A1_X)
  sb.io.ibuffer_if_ctrl.reg_idx1 := io.dest
  sb.io.if_ctrl := 0.U.asTypeOf(sb.io.if_ctrl)
  sb.io.if_ctrl.wvd := io.vector
  sb.io.if_ctrl.wxd := !io.vector
  sb.io.if_ctrl.reg_idxw := io.dest
  sb.io.if_fire := io.issue
  sb.io.wb_v_ctrl := 0.U.asTypeOf(sb.io.wb_v_ctrl)
  sb.io.wb_x_ctrl := 0.U.asTypeOf(sb.io.wb_x_ctrl)
  sb.io.wb_v_ctrl.reg_idxw := io.wbDest
  sb.io.wb_x_ctrl.reg_idxw := io.wbDest
  sb.io.wb_v_ctrl.wvd := true.B
  sb.io.wb_x_ctrl.wxd := true.B
  sb.io.wb_v_fire := io.wbV
  sb.io.wb_x_fire := io.wbX
  sb.io.fence_end := io.lsuIdle
  sb.io.br_ctrl := false.B
  sb.io.op_colV_in_fire := false.B
  sb.io.op_colV_out_fire := false.B
  sb.io.op_colX_in_fire := false.B
  sb.io.op_colX_out_fire := false.B
  io.delay := sb.io.delay
}

class ScoreboardEndprgTest extends AnyFreeSpec with ChiselScalatestTester {
  private def init(d: ScoreboardEndprgHarness): Unit = {
    d.io.barrier.poke(true.B)
    d.io.stackOp.poke(true.B)
    d.io.lsuIdle.poke(true.B)
    d.io.issue.poke(false.B)
    d.io.vector.poke(false.B)
    d.io.dest.poke(0.U)
    d.io.wbX.poke(false.B)
    d.io.wbV.poke(false.B)
    d.io.wbDest.poke(0.U)
    d.io.sourceV.poke(false.B)
    d.reset.poke(true.B)
    d.clock.step(2)
    d.reset.poke(false.B)
    d.io.delay.expect(false.B)
  }

  private def issue(d: ScoreboardEndprgHarness, vector: Boolean, dest: Int): Unit = {
    d.io.issue.poke(true.B)
    d.io.vector.poke(vector.B)
    d.io.dest.poke(dest.U)
    d.clock.step()
    d.io.issue.poke(false.B)
  }

  "an outstanding destination blocks ENDPRG until the next cycle after writeback except x0" in {
    test(new ScoreboardEndprgHarness) { d =>
      init(d)
      for (vector <- Seq(false, true); dest <- 0 until (1 << d.width)) {
        issue(d, vector, dest)
        val busy = vector || dest != 0
        d.io.delay.expect(busy.B)
        d.io.wbDest.poke(dest.U)
        d.io.wbV.poke(vector.B)
        d.io.wbX.poke((!vector).B)
        d.io.delay.expect(busy.B)
        d.clock.step()
        d.io.wbV.poke(false.B)
        d.io.wbX.poke(false.B)
        d.io.delay.expect(false.B)
      }
    }
  }

  "the last producer in either register file and a busy LSU each hold the slot" in {
    test(new ScoreboardEndprgHarness) { d =>
      init(d)
      issue(d, true, 33)
      issue(d, false, 33)
      issue(d, true, 1)
      d.io.wbDest.poke(33.U)
      d.io.wbV.poke(true.B)
      d.io.wbX.poke(true.B)
      d.clock.step()
      d.io.delay.expect(true.B)
      d.io.wbX.poke(false.B)
      d.io.wbDest.poke(1.U)
      d.io.lsuIdle.poke(false.B)
      d.clock.step()
      d.io.wbV.poke(false.B)
      d.io.delay.expect(true.B)
      d.io.lsuIdle.poke(true.B)
      d.io.delay.expect(false.B)
    }
  }

  "ordinary barriers and SIMT operations retain existing dependency checks" in {
    test(new ScoreboardEndprgHarness) { d =>
      init(d)
      issue(d, true, 33)
      d.io.lsuIdle.poke(false.B)
      for ((barrier, stackOp) <- Seq((true, false), (false, true), (false, false))) {
        d.io.barrier.poke(barrier.B)
        d.io.stackOp.poke(stackOp.B)
        d.io.sourceV.poke(false.B)
        d.io.delay.expect(false.B)
        d.io.sourceV.poke(true.B)
        d.io.delay.expect(true.B)
      }
    }
  }
}
