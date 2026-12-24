package pipeline

import chisel3._
import chisel3.util._
import hardfloat.{AddRecFN, MulRecFN, RecFNToRecFN, fNFromRecFN, recFNFromFN}
import top.parameters._

object WarpMMA {
  def selected(ctrl: CtrlSigs): Bool = ctrl.tc && ctrl.inst(6, 0) === "h0a".U
  def aRegs(word: UInt): UInt = Mux(word(25), 4.U, 2.U)
  def bRegs(word: UInt): UInt = Mux(word(26), 4.U, 2.U)
  def dRegs(word: UInt): UInt = 1.U(4.W) << (word(25) +& word(26) + word(12))
}

/** Serialized full-warp MMA for the Ventus 0x0a encodings.
  *
  * One architectural dispatch, one outstanding collector request at a time.
  * All inputs are buffered before the first output (also permits overlapping
  * register groups). The warp's scoreboard waits for the last writeback.
  * Each step rounds the product and the sum separately to binary32, RNE.
  */
class WarpMMA extends Module {
  require(num_thread == 32 && xLen == 32)
  val io = IO(new Bundle {
    val dispatch = Flipped(Decoupled(new CtrlSigs))
    val readReq = Decoupled(new CtrlSigs)
    val operands = Flipped(Decoupled(new vExeData))
    val wb = Decoupled(new WriteVecCtrl)
  })
  val idle :: request :: capture :: multiply :: accumulate :: write :: Nil = Enum(6)
  val state = RegInit(idle)
  val op = Reg(new CtrlSigs)
  val word = op.inst
  val aCount = WarpMMA.aRegs(word)
  val bCount = WarpMMA.bRegs(word)
  val dCount = WarpMMA.dRegs(word)
  val index = RegInit(0.U(3.W))
  val a = Reg(Vec(4, Vec(32, UInt(32.W))))
  val b = Reg(Vec(4, Vec(32, UInt(32.W))))
  val c = Reg(Vec(8, Vec(32, UInt(32.W))))
  val result = Reg(Vec(32, UInt(32.W)))
  val element = RegInit(0.U(8.W))
  val k = RegInit(0.U(4.W))

  io.dispatch.ready := state === idle
  when (io.dispatch.fire) {
    val ctrl = io.dispatch.bits
    assert(ctrl.reg_idx1 +& WarpMMA.aRegs(ctrl.inst) <= 256.U)
    assert(ctrl.reg_idx2 +& WarpMMA.bRegs(ctrl.inst) <= 256.U)
    assert(ctrl.reg_idxw +& WarpMMA.dRegs(ctrl.inst) <= 256.U)
    op := ctrl
    index := 0.U
    element := 0.U
    k := 0.U
    state := request
  }

  // Re-read the base register when a shorter group is exhausted. This avoids
  // speculative reads beyond the group without changing the collector ABI.
  io.readReq.valid := state === request
  io.readReq.bits := op
  io.readReq.bits.reg_idx1 := op.reg_idx1 + Mux(index < aCount, index, 0.U)
  io.readReq.bits.reg_idx2 := op.reg_idx2 + Mux(index < bCount, index, 0.U)
  io.readReq.bits.reg_idx3 := op.reg_idxw + Mux(index < dCount, index, 0.U)
  when (io.readReq.fire) { state := capture }
  io.operands.ready := state === capture
  when (io.operands.fire) {
    assert(io.operands.bits.mask.asUInt.andR, "MMA requires all 32 active lanes")
    assert(io.operands.bits.ctrl.wid === op.wid)
    when (index < aCount) { a(index(1,0)) := io.operands.bits.in1 }
    when (index < bCount) { b(index(1,0)) := io.operands.bits.in2 }
    when (index < dCount) { c(index) := io.operands.bits.in3 }
    val next = index +& 1.U
    when (next < aCount || next < bCount || next < dCount) {
      index := next
      state := request
    }.otherwise { state := multiply }
  }

  def halfToSingle(bits: UInt): UInt = {
    val cvt = Module(new RecFNToRecFN(5, 11, 8, 24))
    cvt.io.in := recFNFromFN(5, 11, bits)
    cvt.io.roundingMode := 0.U
    cvt.io.detectTininess := 1.U
    cvt.io.out
  }
  def half(bits: UInt, upper: Bool): UInt = Mux(upper, bits(31,16), bits(15,0))
  def readAB(regs: Vec[Vec[UInt]], i: UInt): UInt = {
    val offset = Mux(word(27), i(6,0), i(7,1))
    val data = regs(offset(6,5))(offset(4,0))
    val short = half(data, i(0))
    val fp32 = Mux(word(27), Cat(data(31,13), 0.U(13.W)), Cat(short, 0.U(16.W)))
    Mux(word(28), halfToSingle(short), recFNFromFN(8, 24, fp32))
  }
  def linear(major: UInt, minor: UInt, wide: Bool): UInt =
    Mux(wide, Cat(major, minor), Cat(major, minor(2,0)))
  val m = Mux(word(26), element(7,4), element(6,3))
  val n = Mux(word(26), element(3,0), element(2,0))
  val ai = Mux(word(14), linear(k, m, word(25)), linear(m, k, !word(27)))
  val bi = Mux(word(13), linear(n, k, !word(27)), linear(k, n, word(26)))
  val offset = Mux(word(12), element, element >> 1)
  val lane = offset(4,0)
  val group = offset(7,5)
  val inputC = c(group)(lane)
  val initial = Mux(word(12), recFNFromFN(8, 24, inputC),
                    halfToSingle(half(inputC, element(0))))

  val mul = Module(new MulRecFN(8, 24))
  mul.io.a := readAB(a, ai)
  mul.io.b := readAB(b, bi)
  mul.io.roundingMode := 0.U
  mul.io.detectTininess := true.B
  val product = RegEnable(mul.io.out, state === multiply)
  val acc = Reg(UInt(33.W))
  val add = Module(new AddRecFN(8, 24))
  add.io.a := acc
  add.io.b := product
  add.io.subOp := false.B
  add.io.roundingMode := 0.U
  add.io.detectTininess := true.B
  val narrow = Module(new RecFNToRecFN(8, 24, 5, 11))
  narrow.io.in := add.io.out
  narrow.io.roundingMode := 0.U
  narrow.io.detectTininess := 1.U
  val short = fNFromRecFN(5, 11, narrow.io.out)
  val lo = Reg(UInt(16.W))
  when (state === multiply) {
    when (k === 0.U) { acc := initial }
    state := accumulate
  }
  when (state === accumulate) {
    acc := add.io.out
    state := multiply
    k := k + 1.U
    when (k === Mux(word(27), 7.U, 15.U)) {
      k := 0.U
      when (word(12) || element(0)) {
        result(lane) := Mux(word(12), fNFromRecFN(8, 24, add.io.out), Cat(short, lo))
        when (lane.andR) { state := write }.otherwise { element := element + 1.U }
      }.otherwise {
        lo := short
        element := element + 1.U
      }
    }
  }
  io.wb.valid := state === write
  io.wb.bits.warp_id := op.wid
  io.wb.bits.reg_idxw := op.reg_idxw + group
  io.wb.bits.wvd := true.B
  io.wb.bits.wvd_mask.foreach(_ := true.B)
  io.wb.bits.wb_wvd_rd := result
  if (SPIKE_OUTPUT) io.wb.bits.spike_info.get := op.spike_info.get
  when (io.wb.fire) {
    element := element + 1.U
    state := Mux(group +& 1.U === dCount, idle, multiply)
  }
}
