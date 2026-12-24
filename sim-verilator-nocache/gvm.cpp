// GVM 核心类的实现

#include <algorithm>
#include <bit>
#include <cstdint>
#include <map>
#include <vector>
#include <memory>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <spdlog/logger.h>

#include "../../spike/gvmref/gvmref_interface.h"
#include "gvm_global_var.hpp"
#include "gvm.hpp"
#include "ventus_rtlsim.h"
#include "../sim-verilator/gvm_compare.hpp"
#include "../sim-verilator/gvm_store_check.hpp"
#include "../sim-verilator/gvm_mma.hpp"
#include "gvm_structs.hpp"
#include "../sim-verilator/gvm_policy.hpp"
extern "C" int gvmref_release_warp(uint32_t, uint32_t) __attribute__((weak));
#include "../sim-verilator/gvm_effects_check.hpp"
#include <bitset>
#include <array>
#include "gvm_macro.h"
#include <string>
#include <cassert>
#include <cstdlib>

//
// ------------------------- insn related ----------------------------------------
//

uint64_t gvm_t::makeHwWarpKey(uint32_t sm_id, uint32_t hardware_warp_id) {
  return (static_cast<uint64_t>(sm_id) << 32) | hardware_warp_id;
}

uint64_t gvm_t::makeSmWgslotKey(uint32_t sm_id, uint32_t wg_slot_id) {
  return (static_cast<uint64_t>(sm_id) << 32) | wg_slot_id;
}

uint32_t gvm_t::getNumWgSlotPerSm() {
  static uint32_t num_wg_slot_per_sm = 0;
  if (num_wg_slot_per_sm != 0) {
    return num_wg_slot_per_sm;
  }

  if (ventus_rtlsim_get_parameter("num_block", &num_wg_slot_per_sm) != 0 || num_wg_slot_per_sm == 0) {
    logger->error("GVM INTERNAL error: failed to query RTL parameter num_block.");
    assert((finishCoverage("internal_assert"), false));
  }
  return num_wg_slot_per_sm;
}

void gvm_t::bindWorkgroupSlotOrDie(uint32_t software_wg_id, uint32_t slot_linear) {
  auto& binding = workgroup_runtime_bindings[software_wg_id];
  if (binding.pds_slot_valid) {
    if (binding.pds_slot_linear != slot_linear) {
      setFatalMismatch(fmt::format(
          "workgroup {} observed inconsistent PDS slot_linear: old={}, new={}",
          software_wg_id,
          binding.pds_slot_linear,
          slot_linear
      ));
    }
    return;
  }

  binding.pds_slot_valid = true;
  binding.pds_slot_linear = slot_linear;
  if (gvmref_bind_workgroup_slot(software_wg_id, slot_linear) != 0) {
    setFatalMismatch(fmt::format(
        "gvmref_bind_workgroup_slot failed for workgroup {}, slot_linear={}",
        software_wg_id,
        slot_linear
    ));
  }
}

void gvm_t::bindWorkgroupLdsBaseOrDie(uint32_t software_wg_id, uint32_t lds_base) {
  auto& binding = workgroup_runtime_bindings[software_wg_id];
  if (binding.lds_base_valid) {
    if (binding.lds_base != lds_base) {
      setFatalMismatch(fmt::format(
          "workgroup {} observed inconsistent LDS base: old=0x{:08x}, new=0x{:08x}",
          software_wg_id,
          binding.lds_base,
          lds_base
      ));
    }
    return;
  }

  binding.lds_base_valid = true;
  binding.lds_base = lds_base;
  if (gvmref_bind_workgroup_lds_base(software_wg_id, lds_base) != 0) {
    setFatalMismatch(fmt::format(
        "gvmref_bind_workgroup_lds_base failed for workgroup {}, lds_base=0x{:08x}",
        software_wg_id,
        lds_base
    ));
  }
}

dut_active_warp_t* gvm_t::findWarpByHw(uint32_t sm_id, uint32_t hardware_warp_id) {
  auto it = hw_warp_to_sw_warp.find(makeHwWarpKey(sm_id, hardware_warp_id));
  if (it == hw_warp_to_sw_warp.end()) {
    return nullptr;
  }
  auto warp_it = dut_active_warps.find(it->second);
  if (warp_it == dut_active_warps.end()) {
    return nullptr;
  }
  return &warp_it->second;
}

const dut_active_warp_t* gvm_t::findWarpByHw(uint32_t sm_id, uint32_t hardware_warp_id) const {
  auto it = hw_warp_to_sw_warp.find(makeHwWarpKey(sm_id, hardware_warp_id));
  if (it == hw_warp_to_sw_warp.end()) {
    return nullptr;
  }
  auto warp_it = dut_active_warps.find(it->second);
  if (warp_it == dut_active_warps.end()) {
    return nullptr;
  }
  return &warp_it->second;
}

void gvm_t::setFatalMismatch(const std::string& msg) {
  fatal_mismatch = true;
  fatal_mismatch_msg = msg;
  logger->error("GVM ERROR[FATAL]: {}", msg);
  if (coverage) coverage->finish("fatal_mismatch", msg.c_str());
  std::abort();
}

bool gvm_t::isInsnCareCached(
    uint32_t insn, const std::vector<care_insn_t>& care_insns, std::unordered_map<uint32_t, bool>& cache
) {
  auto it = cache.find(insn);
  if (it != cache.end()) {
    return it->second;
  }
  bool hit = false;
  for (const auto& pattern : care_insns) {
    if ((insn & pattern.mask) == pattern.value) {
      hit = true;
      break;
    }
  }
  cache.emplace(insn, hit);
  return hit;
}

bool gvm_t::isInsnCare(uint32_t insn, const std::vector<care_insn_t>& care_insns) {
  // 判断指令是否 care
  for (const auto& pattern : care_insns) {
    if ((insn & pattern.mask) == pattern.value) {
      return true;
    }
  }
  return false;
}

uint32_t gvm_t::getInsnRd(uint32_t insn) {
  return (insn >> 7) & 0x1f;
}

void gvm_t::disasm(uint32_t insn, char* insn_name) {
  // Hash all 32 bits. Tags prevent aliasing between different instructions
  // or operand encodings. Never cache the result of an ambiguous decode.
  const bool cache = gvm_coverage_t::disasmCacheEnabled();
  auto& slot = disasm_cache[(insn * 0x9e3779b1u) >> 24];
  if (cache && slot.name && slot.word == insn) {
    if (coverage) ++coverage->disasm_hits;
    std::strcpy(insn_name, slot.name);
    return;
  }
  if (coverage) ++coverage->disasm_scans;
  const char* name = nullptr;
  for (const auto& pattern : disasm_table) {
    if ((insn & pattern.mask) != pattern.value) continue;
    if (name) {
      logger->error("GVM INTERNAL error: multiple disasm matches for insn 0x{:08x}: {} {}",
                    insn, name, pattern.name);
      assert((finishCoverage("internal_assert"), false));
      std::strcpy(insn_name, " ");
      return;
    }
    name = pattern.name;
  }
  if (!name) name = " ";
  if (cache) slot = {insn, name};
  std::strcpy(insn_name, name);
}

//
// ------------------------- gvm_t::getDut() ----------------------------------------------
//

static std::array<bool, 32> unpack_to_array(uint32_t v, size_t n) {
    std::bitset<32> bs(v);
    std::array<bool, 32> a{};
    for (size_t i = 0; i < n; ++i) {
        a[i] = bs[i]; // 保持一致：a[0] 对应最低位
    }
    return a;
}

static std::string mask_to_string(const std::array<bool, 32>& mask, size_t n) {
    std::string s;
    for (size_t i = 0; i < n; ++i) {
        s.push_back(mask[i] ? '1' : '0');
    }
    return s;
}

void gvm_t::finishCoverage(const char* event) noexcept {
  for (const auto& [key, warp] : dut_active_warps) {
    for (const auto& [id, writes] : warp.mma) {
      std::fprintf(stderr, "GVM ERROR[MMA_PENDING]: sm_id=%u hw_warp_id=%u dispatch_id=%u groups=%zu\n",
                   warp.sm_id, warp.hardware_warp_id, id, writes.size());
    }
  }
  if (gvm_effects::enabled() && std::strcmp(event, "finish") == 0 &&
      (!effects.active.empty() || !effects.linearized.empty())) {
    std::fprintf(stderr, "GVM ERROR[EFFECT_PENDING]: pending=%zu unmatched_atomic_addresses=%zu\n",
                 effects.active.size(), effects.linearized.size());
    if (coverage) ++coverage->effect_protocol_errors;
  }
  if (coverage) coverage->finish(event);
  if (gvm_coverage_t::drainEnabled() && std::strcmp(event, "finish") == 0) {
    for (const auto& [key, warp] : dut_active_warps) {
      std::fprintf(stderr,
          "GVM WARN[DRAIN_PENDING]: sm_id=%u hw_warp_id=%u endprg=%u entries=%zu pending_regs=%zu pending_stores=%zu next_id=%u\n",
          warp.sm_id, warp.hardware_warp_id, unsigned(warp.end_dispatched), warp.insns.size(),
          warp.pending_single_insn_cmp_dispatch_ids.size(), warp.stores.size(), warp.next_retire_dispatch_id);
    }
  }
  if (gvm_store::enabled() && std::strcmp(event, "finish") == 0) {
    for (const auto& [key, warp] : dut_active_warps) {
      if (!warp.stores.empty()) {
        std::fprintf(stderr, "GVM ERROR[STORE_PENDING]: sm_id=%u hw_warp_id=%u count=%zu first_dispatch_id=%u\n",
                     warp.sm_id, warp.hardware_warp_id, warp.stores.size(), warp.stores.begin()->first);
      }
    }
  }
}

void gvm_t::getDut() {
  if (gvm_effects::enabled() && (!gvmref_get_write_lanes || !gvmref_get_csr_after || !gvmref_get_xreg)) {
    setFatalMismatch("VENTUS_GVM_EFFECTS=1 requires Spike commit-log, CSR and register accessors");
    return;
  }
  if (gvm_store::enabled() && !gvm_effects::enabled() && !gvmref_get_last_store) {
    setFatalMismatch("VENTUS_GVM_STORE=1 requires a Spike library with gvmref_get_last_store");
  }
  if (!pending_step && g_cta2warp_data.empty() && g_insn_dispatch_data.empty()
      && g_scalar_store_data.empty() && g_xreg_wb_data.empty() && g_vreg_wb_data.empty()
      && g_bar_done_data.empty() && g_warp_xreg_init_data.empty() && g_warp_vreg_init_data.empty()) {
    if (coverage) ++coverage->idle_skipped;
    return;
  }
  pending_step = true;
  getDutWarpNew(); // 添加新 warp 条目
  getDutWarpFinish(); // 删除已完成 warp 条目
  getDutInsnDispatch(); // 添加新指令条目，其中不关心的指令直接置为 single_insn_cmp.cmp_pass = 1
  getDutInsnFinish(); // 标记指令条目为已完成，维护 dut_done 与 dut_result
  // 为了降低开销，不再每周期读取全量标量/向量寄存器堆
  // 仅在新warp分配时，读取并同步标量/向量寄存器堆到REF
  getDutXReg();
  getDutVReg();
  clearGlobal(); // 清空全局变量
}

void gvm_t::getDutWarpNew() {
  for (const auto& item : g_cta2warp_data) {
    dut_active_warp_t d{};
    d.sm_id = item.sm_id;
    d.hardware_warp_id = item.hardware_warp_id;
    d.software_wg_id = item.software_wg_id;
    d.software_warp_id = item.software_warp_id;
    d.xreg_base = item.sgpr_base;
    d.xreg_usage = g_sgprUsage; // 临时特殊处理
    d.vreg_base = item.vgpr_base;
    d.vreg_usage = g_vgprUsage; // 临时特殊处理
    d.base_dispatch_id_set = 0;
    d.wg_slot_id_in_warp_sche = item.wg_slot_id_in_warp_sche;
    d.num_thread = item.num_thread_in_warp;
    if (d.num_thread == 0 || d.num_thread > 32) {
      setFatalMismatch("GVM requires a warp width in the range 1..32");
      return;
    }

    const warp_key_t key { d.software_wg_id, d.software_warp_id };
    const auto hw = makeHwWarpKey(d.sm_id, d.hardware_warp_id);
    if (dut_active_warps.contains(key)) {
      setFatalMismatch("duplicate live software warp");
    }
    if (const auto* old = findWarpByHw(d.sm_id, d.hardware_warp_id)) {
      // ENDPRG can precede the last VReg callback even beyond the next
      // allocation. Never transfer pending steps, stores or barriers.
      if (!gvm_coverage_t::drainEnabled() || !old->end_dispatched || !old->stores.empty()
          || old->pending_single_insn_cmp_dispatch_ids.empty()
          || !std::all_of(old->insns.begin(), old->insns.end(), [](const auto& pair) {
               return pair.second.retired;
             })) {
        setFatalMismatch("physical warp reused before retirement or without ENDPRG");
      }
      const warp_key_t owner { old->software_wg_id, old->software_warp_id };
      for (const auto id : old->pending_single_insn_cmp_dispatch_ids) {
        const auto& entry = old->insns.at(id);
        const auto& cmp = entry.single_insn_cmp;
        if (entry.care || !cmp.ref_done || cmp.dut_done || cmp.cmp_pass != 0 ||
            !late_vreg.emplace(std::make_pair(hw, id), owner).second) {
          setFatalMismatch("ambiguous or non-vector result at warp reuse");
        }
        logger->debug("GVM late VReg: sm_id={} hw_warp={} old_wg={} old_warp={} id={} pc=0x{:08x} new_wg={} new_warp={}",
                      d.sm_id, d.hardware_warp_id, owner.first, owner.second, id, entry.pc, key.first, key.second);
        if (coverage) ++coverage->late_vreg_expected;
      }
      if (coverage) ++coverage->overlap_reuses;
    }
    dut_active_warps[key] = d;
    hw_warp_to_sw_warp[makeHwWarpKey(d.sm_id, d.hardware_warp_id)] = key;
    sm_wgslot_to_sw_wg[makeSmWgslotKey(d.sm_id, d.wg_slot_id_in_warp_sche)] = d.software_wg_id;
    const uint32_t slot_linear = d.sm_id * getNumWgSlotPerSm() + d.wg_slot_id_in_warp_sche;
    bindWorkgroupSlotOrDie(d.software_wg_id, slot_linear);
    bindWorkgroupLdsBaseOrDie(d.software_wg_id, item.lds_base);
  }
}

void gvm_t::getDutWarpFinish() {
  for (const auto& item : g_insn_dispatch_data) {
    if (item.insn == 0x0000400B) {
      // 0x0000400B 是 endprg 指令
      // delete dut_active_warp
      auto* warp = findWarpByHw(item.sm_id, item.hardware_warp_id);
      if (warp == nullptr) {
        logger->debug(
            "GVM info: endprg dispatched but no active warp found for sm_id {}, hardware_warp_id {}",
            item.sm_id, item.hardware_warp_id
        );
      } else {
        if (!warp->mma.empty()) setFatalMismatch("ENDPRG with incomplete MMA writeback group");
        if (gvm_coverage_t::drainEnabled() || !warp->stores.empty()) {
          if (coverage && !warp->end_dispatched && gvm_coverage_t::drainEnabled()) ++coverage->drain_started;
          warp->end_dispatched = true;
        } else {
          releaseWarp(warp);
        }
      }
    }
  }
}

void gvm_t::releaseWarp(dut_active_warp_t* warp) {
  logger->debug(
      "GVM info: endprg dispatched, deleting warp sm_id {}, hardware_warp_id {}",
      warp->sm_id, warp->hardware_warp_id
  );
  // An older generation must never remove a newer generation's binding.
  auto current = hw_warp_to_sw_warp.find(makeHwWarpKey(warp->sm_id, warp->hardware_warp_id));
  if (current != hw_warp_to_sw_warp.end() &&
      current->second == warp_key_t{warp->software_wg_id, warp->software_warp_id}) {
    hw_warp_to_sw_warp.erase(current);
  }
  bool has_same_wgslot = false;
  for (const auto& active_warp : dut_active_warps) {
    if (active_warp.second.sm_id == warp->sm_id
        && active_warp.second.wg_slot_id_in_warp_sche == warp->wg_slot_id_in_warp_sche
        && !(active_warp.second.software_wg_id == warp->software_wg_id
             && active_warp.second.software_warp_id == warp->software_warp_id)) {
      has_same_wgslot = true;
      break;
    }
  }
  if (!has_same_wgslot) {
    auto group = sm_wgslot_to_sw_wg.find(makeSmWgslotKey(warp->sm_id, warp->wg_slot_id_in_warp_sche));
    if (group != sm_wgslot_to_sw_wg.end() && group->second == warp->software_wg_id)
      sm_wgslot_to_sw_wg.erase(group);
  }
  if (coverage) {
    for (const auto& [id, insn] : warp->insns) {
      auto& bin = coverage->opcode(insn.insn);
      bin.discarded_unretired += !insn.retired;
      bin.discarded_pending += insn.single_insn_cmp.care && insn.single_insn_cmp.cmp_pass == 0;
    }
  }
  if (gvmref_release_warp && gvm_coverage_t::drainEnabled()) {
    const int status = gvmref_release_warp(warp->software_wg_id, warp->software_warp_id);
    if (status < 0) setFatalMismatch("invalid REF workgroup release");
    if (status > 0) {
      workgroup_runtime_bindings.erase(warp->software_wg_id);
      if (coverage) ++coverage->ref_released;
    }
  }
  dut_active_warps.erase({ warp->software_wg_id, warp->software_warp_id });
}

void gvm_t::getDutInsnDispatch() {
  for (const auto& item : g_insn_dispatch_data) {
    insn_t d{}; // REF may return DONT_CARE without populating a result.
    d.pc = item.pc;
    d.insn = item.insn;
    d.extended = item.is_extended;
    d.care = isInsnCareCached(item.insn, retire_care_insns, retire_care_cache);
    d.done = 0;
    d.retired = 0;
    d.single_insn_cmp.care = isInsnCareCached(item.insn, single_insn_cmp_care_insns, single_cmp_care_cache);
    const auto& policy = gvm_policy::config();
    if (d.single_insn_cmp.care && gvm_policy::integer(item.insn)) {
      d.care = policy.gate(item.insn);
      d.single_insn_cmp.care = policy.select(item.insn, item.dispatch_id);
      if (coverage) {
        ++coverage->int_eligible;
        coverage->int_selected += d.single_insn_cmp.care;
      }
    }
    // Preserve the writeback until REF supplies the destination extension.
    // A zero rd field in the dispatched word can also denote x32, x64, ...
    const auto effect = gvm_effects::selected(item.insn);
    const bool sw = !gvm_effects::enabled() && gvm_store::enabled() && gvm_store::is_sw(item.insn);
    const bool mma = gvm_mma::selected(item.insn);
    if (mma && !gvmref_get_last_vregs) setFatalMismatch("MMA requires a reference with vector group support");
    if (sw || mma || effect != gvm_effects::kind::none) {
      d.care = true;
      d.single_insn_cmp.care = true;
    }
    d.single_insn_cmp.dut_done = 0;
    d.single_insn_cmp.ref_done = 0;
    d.single_insn_cmp.cmp_pass = 0;
    if (!d.single_insn_cmp.care) {
      d.single_insn_cmp.cmp_pass = 1; // 不关心的指令直接置为比对通过
    }
    d.dispatch_id = item.dispatch_id;

    auto* warp = findWarpByHw(item.sm_id, item.hardware_warp_id);
    if (warp != nullptr && !warp->end_dispatched) {
      if (late_vreg.contains({makeHwWarpKey(item.sm_id, item.hardware_warp_id), d.dispatch_id})) {
        if (coverage) ++coverage->duplicate_dispatch;
        setFatalMismatch("dispatch ID reused before older vector callback");
      }
      if (!warp->insns.emplace(d.dispatch_id, d).second) {
        if (coverage) ++coverage->duplicate_dispatch;
        logger->error(
            "GVM INTERNAL error: duplicate dispatch_id {} in warp sm_id {}, hardware_warp_id {}",
            d.dispatch_id, item.sm_id, item.hardware_warp_id
        );
        assert((finishCoverage("internal_assert"), false));
      } else {
        if (coverage) {
          coverage->rob_peak = std::max<uint64_t>(coverage->rob_peak, warp->insns.size());
          coverage->opcode(d.insn).dispatch(d.care, d.single_insn_cmp.care, false, false);
        }
        if (mma) {
          warp->mma[d.dispatch_id].reserve(gvm_mma::groups(item.insn));
        } else if (effect != gvm_effects::kind::none) {
          effects.active.try_emplace(gvm_effects::state::key{warp->software_wg_id, warp->software_warp_id, d.dispatch_id});
          if (coverage) {
            ++coverage->effect_counts[unsigned(effect)].selected;
            coverage->store_selected += gvm_effects::store(effect);
          }
        } else if (sw) {
          warp->stores.try_emplace(d.dispatch_id);
          if (coverage) ++coverage->store_selected;
        } else if (d.single_insn_cmp.care) {
          warp->pending_single_insn_cmp_dispatch_ids.insert(d.dispatch_id);
        }
        if (!warp->base_dispatch_id_set) {
          // 设置本 warp 的首条指令的 dispatch_id
          warp->base_dispatch_id = d.dispatch_id;
          warp->base_dispatch_id_set = 1;
          warp->next_retire_dispatch_id = d.dispatch_id;
        }
      }
    } else if (coverage) {
      if (item.insn == 0x0000400B) ++coverage->endprg;
      else ++coverage->no_warp;
    }
    // 目前获取 warp 结束的标志是 endprg dispatch，
    // 但这距离 endprg 真正执行完成还有一段时间，
    // 在此期间仍有其他指令会 dispatch，但 dut_active_warps 中的 warp 已经被删除了
  }
}

void gvm_t::getDutInsnFinish() {
  // 将 insns 中 care 的指令标记为已完成
  // 并记录 insn_t.single_insn_cmp 中 care 的指令的完成信息
  getDutXRegWbFinish();
  getDutVRegWbFinish();
  getDutBarDone();
  getDutScalarStores();
  if (gvm_effects::enabled()) getDutEffects();
}
void gvm_t::getDutXRegWbFinish() {
  for (const auto& item : g_xreg_wb_data) {
    const bool in_retire_care = isInsnCareCached(item.insn, retire_care_insns, retire_care_cache);
    const bool in_barrier = isInsnCareCached(item.insn, barrier_insns, barrier_care_cache);
    if (!in_retire_care || in_barrier) {
      logger->error(
          "GVM ERROR[XREG_WB_TYPE]: unexpected XReg writeback type sm_id={}, hw_warp_id={}, dispatch_id={}, pc=0x{:08x}, insn=0x{:08x}",
          item.sm_id, item.hardware_warp_id, item.dispatch_id, item.pc, item.insn
      );
      continue;
    }
    auto* warp = findWarpByHw(item.sm_id, item.hardware_warp_id);
    if (warp == nullptr) {
      logger->debug(
          "GVM info: xreg wb cannot find active warp sm_id={}, hw_warp_id={}, dispatch_id={}",
          item.sm_id, item.hardware_warp_id, item.dispatch_id
      );
      continue;
    }
    auto insn_it = warp->insns.find(item.dispatch_id);
    if ((insn_it != warp->insns.end()) && (insn_it->second.done != 1)) {
      if (unexpectedStoreCompletion(*warp, insn_it->second, "XREG")) continue;
      if (insn_it->second.pc != item.pc || insn_it->second.insn != item.insn || !insn_it->second.care) {
        logger->error(
            "GVM ERROR[XREG_WB_META]: xreg wb metadata mismatch sm_id={}, hw_warp_id={}, dispatch_id={}, dut_pc=0x{:08x}, dut_insn=0x{:08x}, wb_pc=0x{:08x}, wb_insn=0x{:08x}",
            item.sm_id, item.hardware_warp_id, item.dispatch_id, insn_it->second.pc, insn_it->second.insn, item.pc,
            item.insn
        );
      }
      // 维护 retire 相关变量
      insn_it->second.done = true;
      // 标量也纳入单指令比对
      if (insn_it->second.single_insn_cmp.care == true) {
        insn_it->second.single_insn_cmp.dut_done = 1;
        insn_it->second.single_insn_cmp.dut_result.insn_type = InsnType::XREG;
        insn_it->second.single_insn_cmp.dut_result.xreg_result.rd = item.rd;
        insn_it->second.single_insn_cmp.dut_result.xreg_result.reg_idx = item.reg_idx;
      }
    } else {
      logger->error(
          "GVM ERROR[XREG]: xreg wb cannot match unfinished dispatch_id, sm_id={}, hw_warp_id={}, dispatch_id={}, pc=0x{:08x}, insn=0x{:08x}",
          item.sm_id, item.hardware_warp_id, item.dispatch_id, item.pc, item.insn
      );
    }
  }
}

void gvm_t::getDutVRegWbFinish() {
  for (const auto& item : g_vreg_wb_data) {
    if (gvm_mma::selected(item.second.insn)) {
      gvm_mma::collect(findWarpByHw(item.second.sm_id, item.second.hardware_warp_id), item.second, *logger);
      continue;
    }
    const bool in_barrier = isInsnCareCached(item.second.insn, barrier_insns, barrier_care_cache);
    const bool in_retire = isInsnCareCached(item.second.insn, retire_care_insns, retire_care_cache);
    if (in_barrier || in_retire) {
      logger->error(
          "GVM ERROR[VREG_WB_TYPE]: unexpected VReg writeback type sm_id={}, hw_warp_id={}, dispatch_id={}, pc=0x{:08x}, insn=0x{:08x}",
          item.second.sm_id, item.second.hardware_warp_id, item.second.dispatch_id, item.second.pc, item.second.insn
      );
      continue;
    }
    if (isInsnCareCached(item.second.insn, single_insn_cmp_care_insns, single_cmp_care_cache)) {
      auto* warp = findWarpByHw(item.second.sm_id, item.second.hardware_warp_id);
      const auto id = item.second.dispatch_id;
      const auto hw = makeHwWarpKey(item.second.sm_id, item.second.hardware_warp_id);
      if (auto late = late_vreg.find({hw, id}); late != late_vreg.end()) {
        warp = &dut_active_warps.at(late->second);
        const auto& insn = warp->insns.at(id);
        if (insn.pc != item.second.pc || insn.insn != item.second.insn)
          setFatalMismatch("late VReg callback has inconsistent instruction metadata");
        late_vreg.erase(late);
        if (coverage) ++coverage->late_vreg_received;
      }
      if (warp == nullptr) {
        logger->debug(
            "GVM info: vreg wb cannot find active warp sm_id={}, hw_warp_id={}, dispatch_id={}",
            item.second.sm_id, item.second.hardware_warp_id, item.second.dispatch_id
        );
        continue;
      }
      auto insn_it = warp->insns.find(item.second.dispatch_id);
      if (insn_it != warp->insns.end() && (insn_it->second.single_insn_cmp.dut_done != 1)) {
        if (unexpectedStoreCompletion(*warp, insn_it->second, "VREG")) continue;
        if (insn_it->second.pc != item.second.pc || insn_it->second.insn != item.second.insn ||
            insn_it->second.care != gvm_policy::config().gate(item.second.insn)) {
          logger->error(
              "GVM ERROR[VREG_WB_META]: vreg wb metadata mismatch sm_id={}, hw_warp_id={}, dispatch_id={}, dut_pc=0x{:08x}, dut_insn=0x{:08x}, wb_pc=0x{:08x}, wb_insn=0x{:08x}",
              item.second.sm_id, item.second.hardware_warp_id, item.second.dispatch_id, insn_it->second.pc,
              insn_it->second.insn, item.second.pc, item.second.insn
          );
        }
        // Gating and checking are independent. Even an unsampled instruction
        // must unblock a gate at its actual physical writeback.
        if (insn_it->second.care) insn_it->second.done = true;
        // 维护 single insn cmp 相关变量
        if (insn_it->second.single_insn_cmp.care == true) {
          insn_it->second.single_insn_cmp.dut_done = 1;
          insn_it->second.single_insn_cmp.dut_result.insn_type = InsnType::VREG;
          insn_it->second.single_insn_cmp.dut_result.vreg_result.rd = item.second.rd_data;
          insn_it->second.single_insn_cmp.dut_result.vreg_result.reg_idx = item.second.reg_idx;
          insn_it->second.single_insn_cmp.dut_result.vreg_result.mask = item.second.wvd_mask;
        }
      } else {
        logger->debug(
            "GVM info: vreg wb cannot match unfinished dispatch_id, sm_id={}, hw_warp_id={}, dispatch_id={}, pc=0x{:08x}, insn=0x{:08x}",
            item.second.sm_id, item.second.hardware_warp_id, item.second.dispatch_id, item.second.pc, item.second.insn
        );
      }
    } else {
      logger->warn("GVM WARN[VREG_IGNORED]: ignoring VReg writeback from pc 0x{:08x}, insn 0x{:08x}",
        item.second.pc, item.second.insn);
    }
  }
}

void gvm_t::getDutBarDone() {
  for (const auto& item : g_bar_done_data) {
    if (!isInsnCareCached(item.insn, barrier_insns, barrier_care_cache)
        || !isInsnCareCached(item.insn, retire_care_insns, retire_care_cache)) {
      logger->error(
          "GVM ERROR[BARRIER_DONE_TYPE]: unexpected barrier done event sm_id={}, wg_slot_id={}, pc=0x{:08x}, insn=0x{:08x}",
          item.sm_id, item.wg_slot_id, item.pc, item.insn
      );
      continue;
    }
    if (isInsnCareCached(item.insn, single_insn_cmp_care_insns, single_cmp_care_cache)) {
      logger->error(
          "GVM INTERNAL error: barrier insn should not be in single-insn-cmp list, insn=0x{:08x}",
          item.insn
      );
      assert((finishCoverage("internal_assert"), false));
      continue;
    } // barrier 指令不参与单指令比对
    bool found = false;
    auto sw_it = sm_wgslot_to_sw_wg.find(makeSmWgslotKey(item.sm_id, item.wg_slot_id));
    if (sw_it != sm_wgslot_to_sw_wg.end()) {
      for (auto& warp_it : dut_active_warps) {
        if (warp_it.second.software_wg_id != sw_it->second) {
          continue;
        }
        for (auto& insn: warp_it.second.insns) {
          if (insn.second.pc == item.pc) {
            if (unexpectedStoreCompletion(warp_it.second, insn.second, "BARRIER")) continue;
            if(insn.second.done == false) {
              found = true;
            }
            // 为什么这里不用 dispatch_id 来识别指令？因为各个 warp 的分支行为可能不同
            // 进而导致对同一条 barrier 指令的 dispatch_id 不同
            // 而这里拿到的 dispatch_id 只是最后一个完成的 warp 的 dispatch_id
            // 因此使用 pc 识别 barrier 指令
            if (!insn.second.care) {
              logger->error(
                  "GVM ERROR[BARRIER_DONE_MATCH]: barrier done matched a non-retire-care insn, sm_id={}, wg_slot_id={}, pc=0x{:08x}",
                  item.sm_id, item.wg_slot_id, item.pc
              );
            }
            insn.second.done = true; // 标记该指令已完成
          }
        }
      }
    }
    if(found == false) {
      logger->debug("GVM info: barrier done cannot find unfinished barrier insn, sm_id: {}, wg_slot_id: {}, pc: 0x{:08x}, insn: 0x{:08x}",
        item.sm_id, item.wg_slot_id, item.pc, item.insn);
    }
  }
}

void gvm_t::getDutXReg() {
  if (g_cta2warp_data.empty()) {
    return;
  }
  if (g_warp_xreg_init_data.empty()) {
    logger->warn("GVM WARN[XREG_SYNC]: no xreg snapshot this cycle when new warp exists, skip xreg sync");
    return;
  }
  for (const auto& item : g_cta2warp_data) {
    auto warp_it = dut_active_warps.find({ item.software_wg_id, item.software_warp_id });
    if (warp_it == dut_active_warps.end()) {
      continue;
    }
    auto& warp = warp_it->second;
    const WarpXRegInitData* snapshot = nullptr;
    for (const auto& xreg_item : g_warp_xreg_init_data) {
      if (xreg_item.sm_id == warp.sm_id && xreg_item.hardware_warp_id == warp.hardware_warp_id) {
        snapshot = &xreg_item;
        break;
      }
    }
    if (snapshot == nullptr) {
      logger->warn(
          "GVM WARN[XREG_SYNC]: no xreg snapshot for sm_id {}, hardware_warp_id {}, skip xreg sync",
          warp.sm_id, warp.hardware_warp_id
      );
      continue;
    }
    if (snapshot->xreg_data.size() < warp.xreg_usage) {
      logger->error(
          "GVM INTERNAL error: xreg snapshot too small for warp sw_wg={}, sw_warp={}, snapshot_size={}, xreg_usage={}",
          warp.software_wg_id, warp.software_warp_id, snapshot->xreg_data.size(), warp.xreg_usage
      );
      assert((finishCoverage("internal_assert"), false));
      continue;
    }
    gvmref_warp_xreg_t data;
    data.xreg.assign(snapshot->xreg_data.begin(), snapshot->xreg_data.begin() + warp.xreg_usage);
    if (!data.xreg.empty()) data.xreg[0] = 0;
    gvmref_set_warp_xreg(item.software_wg_id, item.software_warp_id, warp.xreg_usage, std::move(data));
  }
}

void gvm_t::getDutVReg() {
  if (g_cta2warp_data.empty()) {
    return;
  }
  if (g_warp_vreg_init_data.empty()) {
    logger->warn("GVM WARN[VREG_SYNC]: no vreg snapshot this cycle when new warp exists, skip vreg sync");
    return;
  }
  for (const auto& item : g_cta2warp_data) {
    auto warp_it = dut_active_warps.find({ item.software_wg_id, item.software_warp_id });
    if (warp_it == dut_active_warps.end()) {
      continue;
    }
    auto& warp = warp_it->second;
    WarpVRegInitData* snapshot = nullptr;
    for (auto& vreg_item : g_warp_vreg_init_data) {
      if (vreg_item.sm_id == warp.sm_id && vreg_item.hardware_warp_id == warp.hardware_warp_id) {
        snapshot = &vreg_item;
        break;
      }
    }
    if (snapshot == nullptr) {
      logger->warn(
          "GVM WARN[VREG_SYNC]: no vreg snapshot for sm_id {}, hardware_warp_id {}, skip vreg sync",
          warp.sm_id, warp.hardware_warp_id
      );
      continue;
    }
    if (snapshot->vreg_data.size() < warp.vreg_usage) {
      logger->error(
          "GVM INTERNAL error: vreg snapshot too small for warp sw_wg={}, sw_warp={}, snapshot_size={}, vreg_usage={}",
          warp.software_wg_id, warp.software_warp_id, snapshot->vreg_data.size(), warp.vreg_usage
      );
      assert((finishCoverage("internal_assert"), false));
      continue;
    }
    // Initial registers are consumed once. Move the probe buffer directly
    // into the synchronous REF call instead of keeping a copy in the ROB.
    gvmref_warp_vreg_t data{std::move(snapshot->vreg_data)};
    gvmref_set_warp_vreg(item.software_wg_id, item.software_warp_id, warp.vreg_usage, data);
  }
}

void gvm_t::clearGlobal() {
  // 清空全局变量
  g_cta2warp_data.clear();
  g_insn_dispatch_data.clear();
  g_scalar_store_data.clear();
  // g_sgprUsage.clear();
  g_xreg_wb_data.clear();
  g_warp_xreg_init_data.clear();
  g_warp_vreg_init_data.clear();
  g_vreg_wb_data.clear();
  g_bar_done_data.clear();
}

//
// ------------------------- gvm_t::gvmStep() ----------------------------------------------
//

int gvm_t::gvmStep() {
  if (fatal_mismatch) {
    return -1;
  }
  if (!pending_step) return 0;
  pending_step = false;
  checkRetire(); // 判断是否有 retire 指令，并将相关信息写入 retire_info
  stepRef(); // 根据 retire_info 步进 REF，每次步进前确认 PC，维护 ref_done 与 ref_result
  if (fatal_mismatch) {
    return -1;
  }
  doSingleInsnCmp();
  clearInsnItem(); // 删除已 retire 且已 single_insn_cmp 通过的指令条目
  resetRetireInfo(); // 重置 retire_info
  return fatal_mismatch ? -1 : 0;
}


void gvm_t::checkRetire() {
  for (auto& warp: dut_active_warps) {
    auto it = warp.second.insns.find(warp.second.next_retire_dispatch_id);
    if (!(it == warp.second.insns.end() || it->second.retired == false)) {
      logger->error(
          "GVM INTERNAL error: next_retire_dispatch_id already retired, sw_wg={}, sw_warp={}, dispatch_id={}",
          warp.second.software_wg_id, warp.second.software_warp_id, warp.second.next_retire_dispatch_id
      );
      assert((finishCoverage("internal_assert"), false));
      continue;
    }

    if (it == warp.second.insns.end()) {
      continue;
    }

    auto insn_it_begin = it;
    uint32_t final_cnt = 0;
    uint32_t temp_retire_cnt = 0;
    bool barriered = false;
    for (; it != warp.second.insns.end(); ++it) {
      if (it->second.care == false) {
        if (isInsnCareCached(it->second.insn, barrier_insns, barrier_care_cache)) {
          logger->error("GVM INTERNAL error: barrier insn cannot be non-retire-care");
          assert((finishCoverage("internal_assert"), false));
        }
        temp_retire_cnt++;
      } else if (it->second.done == true) {
        final_cnt += temp_retire_cnt;
        temp_retire_cnt = 0;
        final_cnt++;
        if(isInsnCareCached(it->second.insn, barrier_insns, barrier_care_cache)) {
          barriered = true;
          break;
        }
      } else {
        break;
      }
    }
    // ENDPRG closes admission. Only when we exhausted this ROB without
    // hitting a barrier or an unfinished gate is the trailing non-RGIS
    // suffix eligible. Its pending vector results still require real WB.
    if (warp.second.end_dispatched && it == warp.second.insns.end() && gvm_coverage_t::drainEnabled())
      final_cnt += temp_retire_cnt;
    else if (gvm_policy::config().rgis == gvm_policy::Config::Early && !barriered && temp_retire_cnt) {
      // Advance over an uninterrupted prefix of arithmetic operations only.
      // A subsequent completed gate still vetoes this entire batch below.
      auto next = insn_it_begin;
      std::advance(next, final_cnt);
      for (uint32_t j = 0; j < temp_retire_cnt; ++j, ++next) {
        if (!gvm_policy::integer(next->second.insn) || next->second.extended) break;
        ++final_cnt;
      }
    }
    // Only skip a blocking instruction or a barrier. An exhausted prefix is already at end().
    if (it != warp.second.insns.end()) {
      ++it;
    }
    bool retiring = true;
    for (; it != warp.second.insns.end(); ++it) {
      if (barriered) {
        if (!(it->second.care == false || it->second.done == false)) {
          logger->error(
              "GVM ERROR[BARRIER_CROSS]: insn crossed barrier and completed, sw_wg={}, sw_warp={}, dispatch_id={}",
              warp.second.software_wg_id, warp.second.software_warp_id, it->second.dispatch_id
          );
        }
      }
      else if (it->second.care == true && it->second.done == true) {
        retiring = false;
        break;
      }
    }
    if (final_cnt == 0 || retiring == false) {
      continue;
    }
    retireInfo_t::retire_cnt_item_t r;
    r.sm_id = warp.second.sm_id;
    r.hardware_warp_id = warp.second.hardware_warp_id;
    r.software_wg_id = warp.second.software_wg_id;
    r.software_warp_id = warp.second.software_warp_id;
    r.retire_cnt = final_cnt;
    r.barrier_included = barriered;
    r.barrier_retry = false;
    retire_info.warp_retire_cnt.push_back(r);

    if (barriered) pending_step = true;
    if (!gvm_policy::config().retire_log) continue;
    logger->debug("GVM retire message from gvm_t::checkRetire()");

    // 打印 retire log（遍历最终 retire 的那一段）
    auto print_it = insn_it_begin;
    for (uint32_t i = 0; i < final_cnt && print_it != warp.second.insns.end(); ++i, ++print_it) {
      char insn_name[64];
      disasm(print_it->second.insn, insn_name);
      logger->debug(
        "GVM retire: sm_id: {}, hardware_warp_id: {}, software_wg_id: {}, software_warp_id: {}, dispatch_id: {}, pc: 0x{:08x}, insn: 0x{:08x} {}",
        warp.second.sm_id, warp.second.hardware_warp_id, warp.second.software_wg_id,
        warp.second.software_warp_id, print_it->second.dispatch_id, print_it->second.pc, print_it->second.insn, insn_name
      );
    }
  }
}


// Both writeback.reg_idxw and Spike's commit log carry the logical register
// number including regext. The physical VGPR allocation base is unrelated.
static bool same_vreg_target(const vreg_result_t& dut, const vreg_result_t& ref) {
  return dut.reg_idx == ref.reg_idx && dut.mask == ref.mask;
}

void gvm_t::stepRef() {
  auto step_ref_until_insn = [&](uint32_t software_wg_id, uint32_t software_warp_id,
                                 gvmref_step_return_info_t* ret) -> bool {
    do {
      gvmref_step(software_wg_id, software_warp_id, ret);
      if (coverage) {
        ++coverage->ref_calls;
        coverage->ref_executed += ret->insn_executed != 0;
      }
      if (ret->insn_executed) {
        return true;
      }
    } while (!ret->wg_done);
    return false;
  };

  for (auto& item : retire_info.warp_retire_cnt) {
    // 分别步进 REF 的每个 warp
    auto warp_it = dut_active_warps.find({ item.software_wg_id, item.software_warp_id });
    if (warp_it == dut_active_warps.end() || item.retire_cnt == 0) {
      logger->error(
          "GVM INTERNAL error: invalid retire item sw_wg={}, sw_warp={}, retire_cnt={}",
          item.software_wg_id, item.software_warp_id, item.retire_cnt
      );
      assert((finishCoverage("internal_assert"), false));
      continue;
    }

    for (int i=0; i<item.retire_cnt; i++) {
      gvmref_step_return_info_t gvmref_step_return_info;

      auto& cur_insn = warp_it->second.insns[warp_it->second.next_retire_dispatch_id];

      uint32_t prefix = 0;
      if (cur_insn.extended) {
        if (!step_ref_until_insn(item.software_wg_id, item.software_warp_id, &gvmref_step_return_info)) { // 跳过 regext
          setFatalMismatch("REF reached done while skipping extended instruction");
          return;
        }
        prefix = gvmref_step_return_info.insn;
      }

      // 确认 DUT 与 REF 的 PC 一致
      uint32_t next_gvmref_pc;
      next_gvmref_pc = gvmref_get_next_pc(item.software_wg_id, item.software_warp_id);
      uint32_t next_dut_pc;
      next_dut_pc = cur_insn.pc;
      if (coverage) ++coverage->pc_checks;
      if (next_dut_pc != next_gvmref_pc) {
        if (coverage) ++coverage->pc_mismatches;
        setFatalMismatch(
            fmt::format(
                "PC mismatch sm_id={}, hw_warp_id={}, sw_wg={}, sw_warp={}, dut_next_pc=0x{:08x}, ref_next_pc=0x{:08x}",
                item.sm_id, item.hardware_warp_id, item.software_wg_id, item.software_warp_id, next_dut_pc,
                next_gvmref_pc
            )
        );
        return;
      }

      const auto effect = gvm_effects::selected(cur_insn.insn);
      uint32_t operand = 0;
      if (effect == gvm_effects::kind::atomic) {
        // Read before stepping: an AMO is allowed to overwrite its own rs2.
        gvmref_xreg_t regs;
        gvmref_get_xreg(&regs, item.software_wg_id, item.software_warp_id);
        const uint32_t high = (prefix >> ((prefix & 0x7000u) == 0x3000u ? 23 : 26)) & 7u;
        operand = regs.xpr[(high << 5) | ((cur_insn.insn >> 20) & 31u)];
      }

      // 步进 REF 并维护 insn_t.single_insn_cmp
      if (!step_ref_until_insn(item.software_wg_id, item.software_warp_id, &gvmref_step_return_info)) {
        setFatalMismatch("REF reached done before stepping retired instruction");
        return;
      }
      uint32_t next2_gvmref_pc = gvmref_get_next_pc(item.software_wg_id, item.software_warp_id);
      if (next2_gvmref_pc == next_gvmref_pc) {
        logger->debug(fmt::format("GVM info: REF PC not advanced after step on sm_id: {}, hardware_warp_id: {}, software_wg_id: {}, software_warp_id: {}. REF next PC before step: 0x{:08x}, after step: 0x{:08x}",
          item.sm_id, item.hardware_warp_id, item.software_wg_id, item.software_warp_id, next_gvmref_pc, next2_gvmref_pc));
        if (isInsnCareCached(gvmref_step_return_info.insn, barrier_insns, barrier_care_cache)) {
          if (!isInsnCareCached(cur_insn.insn, barrier_insns, barrier_care_cache)) {
            setFatalMismatch("REF barrier retry matched non-barrier DUT instruction");
            return;
          }
          if (item.barrier_retry) {
            logger->error(
                "GVM INTERNAL error: barrier_retry already set before, sw_wg={}, sw_warp={}",
                item.software_wg_id, item.software_warp_id
            );
            assert((finishCoverage("internal_assert"), false));
          }
          item.barrier_retry = true; // 该 warp 包含 barrier 指令，且 REF PC 未前进，标记 barrier_retry
        }
      }
      // assert(next2_gvmref_pc != next_gvmref_pc); // REF 的 PC 应当已经更新

      auto& cmp = cur_insn.single_insn_cmp;
      if (effect == gvm_effects::kind::none && cmp.care && getInsnRd(cur_insn.insn) == 0 &&
          isInsnCareCached(cur_insn.insn, scalar_single_insn_cmp_care_insns, scalar_single_cmp_care_cache)) {
        const auto& ref = gvmref_step_return_info.insn_result;
        const auto dest = gvm_compare::scalar_destination(prefix, gvmref_step_return_info.insn);
        if ((cur_insn.extended && !gvm_compare::is_register_prefix(prefix)) ||
            gvmref_step_return_info.insn != cur_insn.insn ||
            (ref.insn_type == XREG && ref.xreg_result.reg_idx != dest)) {
          setFatalMismatch(fmt::format("inconsistent scalar REF destination at pc 0x{:08x}, prefix 0x{:08x}, "
                                       "dut_insn 0x{:08x}, ref_insn 0x{:08x}", cur_insn.pc, prefix,
                                       cur_insn.insn, gvmref_step_return_info.insn));
          return;
        }
        // Only discard an actual x0 write. A wrong DUT target (in either
        // direction) must reach the ordinary type / register comparison.
        if (dest == 0 && ref.insn_type == DONT_CARE && cmp.dut_done &&
            cmp.dut_result.insn_type == InsnType::XREG && cmp.dut_result.xreg_result.reg_idx == 0) {
          cmp.care = false;
          cmp.cmp_pass = 1;
          warp_it->second.pending_single_insn_cmp_dispatch_ids.erase(cur_insn.dispatch_id);
          if (coverage) {
            auto& bin = coverage->opcode(cur_insn.insn);
            --bin.pics;
            ++bin.skipped_x0;
          }
        }
      }

      if (gvm_mma::selected(cur_insn.insn)) {
        gvm_mma::check(warp_it->second, cur_insn, prefix, gvmref_step_return_info, *logger, coverage.get());
      } else if (effect != gvm_effects::kind::none) {
        checkEffect(warp_it->second, cur_insn, gvmref_step_return_info, prefix, operand);
      } else if (gvm_store::enabled() && gvm_store::is_sw(cur_insn.insn)) {
        checkScalarStore(warp_it->second, cur_insn, gvmref_step_return_info);
      } else if (cur_insn.single_insn_cmp.care) {
        // 若为 single_insn_cmp.care 的指令，则从 spike 返回值中提取指令执行结果
        switch (gvmref_step_return_info.insn_result.insn_type) {
          // 对于相同的指令类型，gvmref 认为的指令集合可为 RTL 认为的指令集合的子集
          case XREG:
            if (cur_insn.single_insn_cmp.cmp_pass != 0) {
              logger->error(
                  "GVM INTERNAL error: duplicate REF XREG result on dispatch_id={}", cur_insn.dispatch_id
              );
            }
            cur_insn.single_insn_cmp.ref_result.insn_type = InsnType::XREG;
            cur_insn.single_insn_cmp.ref_result.xreg_result.rd =
              gvmref_step_return_info.insn_result.xreg_result.rd;
            cur_insn.single_insn_cmp.ref_result.xreg_result.reg_idx =
              gvmref_step_return_info.insn_result.xreg_result.reg_idx;
            break;
          case VREG:
            if (cur_insn.single_insn_cmp.cmp_pass != 0) {
              logger->error(
                  "GVM INTERNAL error: duplicate REF VREG result on dispatch_id={}", cur_insn.dispatch_id
              );
            }
            cur_insn.single_insn_cmp.ref_result.insn_type = InsnType::VREG;
            cur_insn.single_insn_cmp.ref_result.vreg_result.rd =
              gvmref_step_return_info.insn_result.vreg_result.rd;
            cur_insn.single_insn_cmp.ref_result.vreg_result.reg_idx =
              gvmref_step_return_info.insn_result.vreg_result.reg_idx;
            cur_insn.single_insn_cmp.ref_result.vreg_result.mask =
              unpack_to_array(gvmref_step_return_info.insn_result.vreg_result.mask, warp_it->second.num_thread);

            // 浮点指令结果即时修正：若 DUT/REF 有 bit 差异但误差在容差内，将 DUT 的值覆写到 REF
            // 这样后续的分支指令看到相同的寄存器值，避免因微小浮点差异导致分支方向不同
            if (cur_insn.single_insn_cmp.dut_done
                && cur_insn.single_insn_cmp.dut_result.insn_type == InsnType::VREG
                && isInsnCareCached(cur_insn.insn, fp32_vreg_insns, fp32_vreg_cache)
                && same_vreg_target(cur_insn.single_insn_cmp.dut_result.vreg_result,
                                    cur_insn.single_insn_cmp.ref_result.vreg_result)) {
              bool need_fix = false;
              bool has_real_error = false;
              for (uint32_t i = 0; i < warp_it->second.num_thread; i++) {
                if (cur_insn.single_insn_cmp.dut_result.vreg_result.mask[i]) {
                  uint32_t dut_rd = cur_insn.single_insn_cmp.dut_result.vreg_result.rd[i];
                  uint32_t ref_rd = cur_insn.single_insn_cmp.ref_result.vreg_result.rd[i];
                  if (dut_rd != ref_rd) {
                    if (gvm_compare::fp32_matches(dut_rd, ref_rd, fp32_atol, fp32_rtol)) {
                      need_fix = true;
                    } else {
                      has_real_error = true;
                      break;
                    }
                  }
                }
              }
              if (need_fix && !has_real_error) {
                // REF replaces the entire register, including inactive lanes. Start from
                // its post-step value and patch only the lanes that actually wrote back.
                auto& ref = cur_insn.single_insn_cmp.ref_result.vreg_result;
                const auto& dut = cur_insn.single_insn_cmp.dut_result.vreg_result;
                for (uint32_t i = 0; i < warp_it->second.num_thread; ++i) {
                  if (dut.mask[i]) {
                    if (coverage && ref.rd[i] != dut.rd[i]) ++coverage->vreg_repaired_lanes;
                    ref.rd[i] = dut.rd[i];
                  }
                }
                gvmref_warp_single_vreg_t fix_data;
                fix_data.reg_idx = ref.reg_idx;
                fix_data.data.assign(ref.rd.begin(), ref.rd.end());
                if (coverage) ++coverage->fp_repair_calls;
                gvmref_set_warp_single_vreg(item.software_wg_id, item.software_warp_id, fix_data);
              }
            }
            break;
          case DONT_CARE:
            // No register was reported for this step. Wait for DUT writeback
            // to distinguish an empty vector mask from a real type mismatch.
            cur_insn.single_insn_cmp.ref_result.insn_type = InsnType::DONT_CARE;
            if (coverage) ++coverage->ref_no_result;
            logger->debug("GVM WARN[INSN_TYPE]: no REF register result at pc 0x{:08x}, insn 0x{:08x}",
                          cur_insn.pc, cur_insn.insn);
            break;
        }
        cur_insn.single_insn_cmp.ref_done = true;
      }
      if (!item.barrier_retry) {
        cur_insn.retired = true;
        if (coverage) {
          ++coverage->opcode(cur_insn.insn).retired;
          coverage->drain_retired += warp_it->second.end_dispatched && gvm_coverage_t::drainEnabled();
          if (i == 0) ++coverage->retire_batches;
        }
        warp_it->second.next_retire_dispatch_id++;
      }
    }
  }
  // 步进末尾的 barrier
  for (const auto& item : retire_info.warp_retire_cnt) {
    // 分别步进 REF 的每个 warp
    auto warp_it = dut_active_warps.find({ item.software_wg_id, item.software_warp_id });
    if (warp_it == dut_active_warps.end()) {
      continue;
    }

    if (item.barrier_included && item.barrier_retry) {
      if (coverage) ++coverage->barrier_retries;
      gvmref_step_return_info_t gvmref_step_return_info;
      auto& cur_insn = warp_it->second.insns[warp_it->second.next_retire_dispatch_id];
      if (cur_insn.extended) {
        logger->error("GVM INTERNAL error: barrier insn should not be extended");
        assert((finishCoverage("internal_assert"), false));
      }

      // 确认 DUT 与 REF 的 PC 一致
      uint32_t next_gvmref_pc;
      next_gvmref_pc = gvmref_get_next_pc(item.software_wg_id, item.software_warp_id);
      uint32_t next_dut_pc;
      next_dut_pc = cur_insn.pc;
      if (coverage) ++coverage->pc_checks;
      if (next_dut_pc != next_gvmref_pc) {
        if (coverage) ++coverage->pc_mismatches;
        setFatalMismatch(
            fmt::format(
                "PC mismatch while retry barrier sm_id={}, hw_warp_id={}, sw_wg={}, sw_warp={}, dut_next_pc=0x{:08x}, ref_next_pc=0x{:08x}",
                item.sm_id, item.hardware_warp_id, item.software_wg_id, item.software_warp_id, next_dut_pc,
                next_gvmref_pc
            )
        );
        return;
      }

      // 步进 REF 并维护 insn_t.single_insn_cmp
      if (!step_ref_until_insn(item.software_wg_id, item.software_warp_id, &gvmref_step_return_info)) {
        setFatalMismatch("REF reached done before retrying barrier instruction");
        return;
      }
      uint32_t next2_gvmref_pc = gvmref_get_next_pc(item.software_wg_id, item.software_warp_id);
      if (next2_gvmref_pc == next_gvmref_pc) {
        logger->debug(fmt::format("GVM info: REF PC not advanced after step on sm_id: {}, hardware_warp_id: {}, software_wg_id: {}, software_warp_id: {}. REF next PC before step: 0x{:08x}, after step: 0x{:08x}",
          item.sm_id, item.hardware_warp_id, item.software_wg_id, item.software_warp_id, next_gvmref_pc, next2_gvmref_pc));
        logger->debug(
            "GVM info: REF barrier is still waiting for the workgroup; keep barrier unretired and retry later"
        );
        continue;
      }
      // assert(next2_gvmref_pc != next_gvmref_pc); // REF 的 PC 应当已经更新

      if (cur_insn.single_insn_cmp.care) {
        logger->error("GVM INTERNAL error: barrier insn should not enter single-insn-cmp");
        assert((finishCoverage("internal_assert"), false));
      }
      cur_insn.retired = true;
      if (coverage) {
        ++coverage->opcode(cur_insn.insn).retired;
        coverage->drain_retired += warp_it->second.end_dispatched && gvm_coverage_t::drainEnabled();
        if (item.retire_cnt == 1) ++coverage->retire_batches;
      }
      warp_it->second.next_retire_dispatch_id++;
    }
  }
}

int gvm_t::doSingleInsnCmp() {
  for (auto& warpIt : dut_active_warps) {
    auto& warp = warpIt.second;
    for (auto it = warp.pending_single_insn_cmp_dispatch_ids.begin(); it != warp.pending_single_insn_cmp_dispatch_ids.end();) {
      auto insnIt = warp.insns.find(*it);
      if (insnIt == warp.insns.end()) {
        it = warp.pending_single_insn_cmp_dispatch_ids.erase(it);
        continue;
      }
      if (insnIt->second.single_insn_cmp.dut_done && insnIt->second.single_insn_cmp.ref_done) {
        switch (insnIt->second.single_insn_cmp.dut_result.insn_type) {
            case InsnType::XREG: {
              if (insnIt->second.single_insn_cmp.ref_result.insn_type != InsnType::XREG) {
                logger->error(
                    "GVM ERROR[XREG]: insn type mismatch at sm_id {}, hw_warp_id {}, sw_wg {}, sw_warp {}, dispatch_id {}, pc 0x{:08x}, insn 0x{:08x}, dut_type=XREG",
                    warp.sm_id, warp.hardware_warp_id, warp.software_wg_id, warp.software_warp_id,
                    insnIt->second.dispatch_id, insnIt->second.pc, insnIt->second.insn
                );
                insnIt->second.single_insn_cmp.cmp_pass = -1;
                break;
              }
              const auto& dut = insnIt->second.single_insn_cmp.dut_result.xreg_result;
              const auto& ref = insnIt->second.single_insn_cmp.ref_result.xreg_result;
              const auto word = insnIt->second.insn;
              if (coverage && gvm_compare::is_mstatus(word)) {
                ++coverage->mstatus_checks;
                coverage->mstatus_raw_differences += (dut.rd != ref.rd);
              }
              if (dut.reg_idx != ref.reg_idx || !gvm_compare::scalar_matches(word, dut.rd, ref.rd)) {
                logger->error(fmt::format(
                  "GVM ERROR[XREG]: insn result mismatch sm_id {}, hardware_warp_id {}, software_wg_id {}, software_warp_id {}, dispatch_id {}, pc 0x{:08x}, insn 0x{:08x}, insn_type XREG, DUT reg_idx: {}, REF reg_idx: {}, DUT rd: 0x{:08x}, REF rd: 0x{:08x}",
                  warp.sm_id, warp.hardware_warp_id, warp.software_wg_id,
                  warp.software_warp_id, insnIt->second.dispatch_id, insnIt->second.pc, insnIt->second.insn,
                  insnIt->second.single_insn_cmp.dut_result.xreg_result.reg_idx,
                  insnIt->second.single_insn_cmp.ref_result.xreg_result.reg_idx,
                  insnIt->second.single_insn_cmp.dut_result.xreg_result.rd,
                  insnIt->second.single_insn_cmp.ref_result.xreg_result.rd
                ));
                insnIt->second.single_insn_cmp.cmp_pass = -1;
              } else {
                insnIt->second.single_insn_cmp.cmp_pass = 1;
              }
              break;
            }
            case InsnType::VREG: {
              auto& cmp = insnIt->second.single_insn_cmp;
              const auto& dut = cmp.dut_result.vreg_result;
              const auto& ref = cmp.ref_result.vreg_result;
              if (coverage)
                coverage->vreg_active_lanes += std::count(dut.mask.begin(), dut.mask.begin() + warp.num_thread, true);
              // CSR.scala asserts all physical mask bits, including padding
              // lanes in short warps. Verify this independent RTL invariant
              // before comparing logical lanes. Other opcodes keep bit-exact masks.
              if (gvm_compare::is_coordinate_csr(insnIt->second.insn)) {
                if (coverage) {
                  ++coverage->coordinate_csrs;
                  coverage->coordinate_padding += dut.mask.size() - warp.num_thread;
                }
                if (!std::all_of(dut.mask.begin(), dut.mask.end(), [](bool bit) { return bit; })) {
                  if (coverage) ++coverage->coordinate_mask_errors;
                  logger->error("GVM ERROR[VREG]: CSRRSV physical mask mismatch sw_wg={} sw_warp={} "
                                "dispatch_id={} pc=0x{:08x} width={} mask={}",
                                warp.software_wg_id, warp.software_warp_id, insnIt->second.dispatch_id,
                                insnIt->second.pc, warp.num_thread, mask_to_string(dut.mask, dut.mask.size()));
                  cmp.cmp_pass = -1;
                  break;
                }
                std::fill(cmp.dut_result.vreg_result.mask.begin() + warp.num_thread,
                          cmp.dut_result.vreg_result.mask.end(), false);
              }
              if (std::none_of(dut.mask.begin(), dut.mask.end(), [](bool active) { return active; })
                  && (cmp.ref_result.insn_type == InsnType::DONT_CARE
                      || (cmp.ref_result.insn_type == InsnType::VREG && dut.mask == ref.mask))) {
                // Neither side wrote a lane. There is no architectural result to check.
                cmp.cmp_pass = -2;
                break;
              }
              if (cmp.ref_result.insn_type != InsnType::VREG) {
                logger->error(
                    "GVM ERROR[VREG]: insn type mismatch at sm_id {}, hw_warp_id {}, sw_wg {}, sw_warp {}, dispatch_id {}, pc 0x{:08x}, insn 0x{:08x}, dut_type=VREG",
                    warp.sm_id, warp.hardware_warp_id, warp.software_wg_id, warp.software_warp_id,
                    insnIt->second.dispatch_id, insnIt->second.pc, insnIt->second.insn
                );
                cmp.cmp_pass = -1;
                break;
              }
              if (!same_vreg_target(dut, ref)) {
                logger->error(
                  "GVM ERROR[VREG]: DUT and REF vreg insn result writeback mask or reg_idx mismatch at sm_id {}, hardware_warp_id {}, software_wg_id {}, software_warp_id {}, dispatch_id {}, pc 0x{:08x}, insn 0x{:08x}, "
                  "insn_type VREG, DUT reg_idx: {}, REF reg_idx: {}, DUT mask: {}, REF mask: {}",
                  warp.sm_id, warp.hardware_warp_id, warp.software_wg_id,
                  warp.software_warp_id, insnIt->second.dispatch_id, insnIt->second.pc, insnIt->second.insn,
                  dut.reg_idx, ref.reg_idx, mask_to_string(dut.mask, dut.mask.size()),
                  mask_to_string(ref.mask, ref.mask.size())
                );
                cmp.cmp_pass = -1;
              } else {
                bool is_fp32 = isInsnCareCached(insnIt->second.insn, fp32_vreg_insns, fp32_vreg_cache);
                for (uint32_t i = 0; i < warp.num_thread; i++) {
                  if (insnIt->second.single_insn_cmp.dut_result.vreg_result.mask[i]) {
                    if (coverage) ++coverage->vreg_compared_lanes;
                    if (is_fp32) {
                      float dut_value = std::bit_cast<float>(dut.rd[i]);
                      float ref_value = std::bit_cast<float>(ref.rd[i]);
                      if (!gvm_compare::fp32_matches(dut.rd[i], ref.rd[i], fp32_atol, fp32_rtol)) {
                        if (coverage) ++coverage->vreg_failed_lanes;
                        logger->error(fmt::format(
                          "GVM ERROR[VREG_FP32]: DUT and REF vreg-float mismatch at sm_id {}, hardware_warp_id {}, software_wg_id {}, software_warp_id {}, dispatch_id {}, pc 0x{:08x}, insn 0x{:08x}, "
                          "vreg_idx {}, vec_element_idx {}, DUT value: {}, REF value: {}",
                          warp.sm_id, warp.hardware_warp_id, warp.software_wg_id, warp.software_warp_id,
                          insnIt->second.dispatch_id, insnIt->second.pc, insnIt->second.insn,
                          insnIt->second.single_insn_cmp.dut_result.vreg_result.reg_idx,
                          i, dut_value, ref_value
                        ));
                        insnIt->second.single_insn_cmp.cmp_pass = -1;
                      }
                    } else {
                      if (insnIt->second.single_insn_cmp.dut_result.vreg_result.rd[i]
                        != insnIt->second.single_insn_cmp.ref_result.vreg_result.rd[i]) {
                        if (coverage) ++coverage->vreg_failed_lanes;
                        logger->error(fmt::format(
                          "GVM ERROR[VREG]: DUT and REF vreg mismatch at sm_id {}, hardware_warp_id {}, software_wg_id {}, software_warp_id {}, dispatch_id {}, pc 0x{:08x}, insn 0x{:08x}, "
                          "vreg_idx {}, vec_element_idx {}, DUT value: 0x{:08x}, REF value: 0x{:08x}",
                          warp.sm_id, warp.hardware_warp_id, warp.software_wg_id, warp.software_warp_id,
                          insnIt->second.dispatch_id, insnIt->second.pc, insnIt->second.insn,
                          insnIt->second.single_insn_cmp.dut_result.vreg_result.reg_idx,
                          i,
                          insnIt->second.single_insn_cmp.dut_result.vreg_result.rd[i],
                          insnIt->second.single_insn_cmp.ref_result.vreg_result.rd[i]
                        ));
                        insnIt->second.single_insn_cmp.cmp_pass = -1;
                      }
                    }
                  }
                }
                if (insnIt->second.single_insn_cmp.cmp_pass == 0) {
                  insnIt->second.single_insn_cmp.cmp_pass = 1; // 比对通过
                }
              }
              break;
            }
            default: {
              insnIt->second.single_insn_cmp.cmp_pass = -2; // unknown insn type
              break;
            }
          }
          if (insnIt->second.single_insn_cmp.cmp_pass != 0) {
            if (coverage) coverage->opcode(insnIt->second.insn).compared(insnIt->second.single_insn_cmp.cmp_pass);
            it = warp.pending_single_insn_cmp_dispatch_ids.erase(it);
            continue;
          }
        }
      ++it;
      }
  }
  return 0;
}

int gvm_t::doRetireCmp() {
  // 旧版“retire时整堆xreg比对”已停用，标量结果改为单指令比对
  return 0;
}

void gvm_t::clearInsnItem() {
  for (auto it = dut_active_warps.begin(); it != dut_active_warps.end();) {
    auto& warp = *it++;
    if (warp.second.end_dispatched && !gvm_coverage_t::drainEnabled() && warp.second.stores.empty()) {
      releaseWarp(&warp.second);
      continue;
    }
    for (auto insn_it = warp.second.insns.begin(); insn_it != warp.second.insns.end(); ) {
      if ((insn_it->second.single_insn_cmp.cmp_pass != 0)
        && (insn_it->second.retired == true)) {
        warp.second.pending_single_insn_cmp_dispatch_ids.erase(insn_it->second.dispatch_id);
        insn_it = warp.second.insns.erase(insn_it);
      }
      else {
        break;
      }
    }
    if (warp.second.end_dispatched && gvm_coverage_t::drainEnabled() && warp.second.insns.empty()) {
      if (coverage) ++coverage->drain_completed;
      releaseWarp(&warp.second);
    }
  }
}

void gvm_t::resetRetireInfo() {
  retire_info.warp_retire_cnt.clear();
}
