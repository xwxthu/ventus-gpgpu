package gvm

import chisel3._
import chisel3.experimental.ExtModule
import chisel3.util._
import top.parameters._

// The payload is one accepted cache line. The callback runs once per request,
// including an empty mask. No lane is inferred from the index of the callback.
class GvmDutMemoryEffect extends ExtModule with HasExtModuleInline {
  require(num_thread <= 32 && xLen == 32)
  val io = IO(new Bundle {
    val clock = Input(Clock())
    val reset = Input(Bool())
    val fire = Input(Bool())
    val sm = Input(UInt(32.W))
    val warp = Input(UInt(32.W))
    val pc = Input(UInt(32.W))
    val inst = Input(UInt(32.W))
    val id = Input(UInt(32.W))
    val mask = Input(UInt(32.W))
    val kind = Input(UInt(32.W))
    val param = Input(UInt(32.W))
    val last = Input(Bool())
    val shared = Input(Bool())
    val addresses = Input(UInt(1024.W))
    val strobes = Input(UInt(128.W))
    val data = Input(UInt(1024.W))
  })
  setInline("GvmDutMemoryEffect.sv",
    """module GvmDutMemoryEffect(
      | input wire io_clock, io_reset, io_fire, io_last, io_shared,
      | input wire [31:0] io_sm, io_warp, io_pc, io_inst, io_id, io_mask, io_kind, io_param,
      | input wire [1023:0] io_addresses, io_data,
      | input wire [127:0] io_strobes
      |);
      | import "DPI-C" function void c_GvmDutMemoryEffect(
      |   input int sm, warp, pc, inst, id, mask, kind, param,
      |   input bit final_beat, shared_mem,
      |   input bit [1023:0] addresses, input bit [127:0] strobes, input bit [1023:0] data);
      | always @(posedge io_clock) if (io_fire && !io_reset)
      |   c_GvmDutMemoryEffect(io_sm, io_warp, io_pc, io_inst, io_id, io_mask, io_kind, io_param,
      |     io_last, io_shared, io_addresses, io_strobes, io_data);
      |endmodule
      |""".stripMargin)
}

// Sample the implemented register bits one edge after the CSR transaction.
class GvmDutCsrEffect extends ExtModule with HasExtModuleInline {
  val io = IO(new Bundle {
    val clock = Input(Clock())
    val reset = Input(Bool())
    val fire = Input(Bool())
    val sm = Input(UInt(32.W))
    val warp = Input(UInt(32.W))
    val pc = Input(UInt(32.W))
    val inst = Input(UInt(32.W))
    val id = Input(UInt(32.W))
    val data = Input(UInt(32.W))
  })
  setInline("GvmDutCsrEffect.sv",
    """module GvmDutCsrEffect(
      | input wire io_clock, io_reset, io_fire,
      | input wire [31:0] io_sm, io_warp, io_pc, io_inst, io_id, io_data
      |);
      | import "DPI-C" function void c_GvmDutCsrEffect(input int sm, warp, pc, inst, id, data);
      | always @(posedge io_clock) if (io_fire && !io_reset)
      |   c_GvmDutCsrEffect(io_sm, io_warp, io_pc, io_inst, io_id, io_data);
      |endmodule
      |""".stripMargin)
}

// The uncached backend reports the same event from its serialized memory loop.
class GvmDutAtomicCommit extends ExtModule with HasExtModuleInline {
  val io = IO(new Bundle {
    val clock = Input(Clock())
    val reset = Input(Bool())
    val fire = Input(Bool())
    val address = Input(UInt(32.W))
    val old = Input(UInt(32.W))
    val data = Input(UInt(32.W))
  })
  setInline("GvmDutAtomicCommit.sv",
    """module GvmDutAtomicCommit(
      | input wire io_clock, io_reset, io_fire,
      | input wire [31:0] io_address, io_old, io_data
      |);
      | import "DPI-C" function void c_GvmDutAtomicCommit(input int address, prior, data);
      | always @(posedge io_clock) if (io_fire && !io_reset)
      |   c_GvmDutAtomicCommit(io_address, io_old, io_data);
      |endmodule
      |""".stripMargin)
}
