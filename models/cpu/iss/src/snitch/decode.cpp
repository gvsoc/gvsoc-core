/*
 * Copyright (C) 2020 GreenWaves Technologies, SAS, ETH Zurich and
 *                    University of Bologna
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * Authors: Germain Haugou, GreenWaves Technologies (germain.haugou@greenwaves-technologies.com)
 *          Kexin Li, ETH Zurich (likexi@ethz.ch)
 */

#include "cpu/iss/include/iss.hpp"
#include <string.h>
#include <stdexcept>

Decode::Decode(Iss &iss)
    : iss(iss)
{
}

void Decode::build()
{
    iss.top.traces.new_trace("decoder", &this->trace, vp::DEBUG);
    this->flush_cache_itf.set_sync_meth(&Decode::flush_cache_sync);
    this->iss.top.new_slave_port("flush_cache", &this->flush_cache_itf, (vp::Block *)this);
    string isa = this->iss.cfg.isa;
    this->isa = strdup(isa.c_str());
    this->has_double = this->iss.cfg.has_double;
}

void Decode::reset(bool active)
{
    if (active)
    {
        this->iss.insn_cache.flush();
#ifdef CONFIG_GVSOC_ISS_SNITCH
        this->iss.mem_map = -1;
#endif
    }
}

uint64_t Decode::decode_ranges(iss_opcode_t opcode, iss_decoder_range_set_t *range_set, bool is_signed)
{
    int nb_ranges = range_set->nb_ranges;
    iss_decoder_range_t *ranges = range_set->ranges;
    ;
    uint64_t result = 0;
    int bits = 0;
    for (int i = 0; i < nb_ranges; i++)
    {
        iss_decoder_range_t *range = &ranges[i];
        result |= iss_get_field(opcode, range->bit, range->width) << range->shift;
        int last_bit = range->width + range->shift;
        if (last_bit > bits)
            bits = last_bit;
    }
    if (is_signed)
        result = iss_get_signed_value(result, bits);
    return result;
}

int Decode::decode_info(iss_insn_t *insn, iss_opcode_t opcode, iss_decoder_arg_info_t *info, bool is_signed)
{
    if (info->type == ISS_DECODER_VALUE_TYPE_RANGE)
    {
        return this->decode_ranges(opcode, &info->u.range_set, is_signed);
    }
    else if (info->type == ISS_DECODER_VALUE_TYPE_UIM)
    {
        return info->u.uim;
    }
    else if (info->type == ISS_DECODER_VALUE_TYPE_SIM)
    {
        return info->u.sim;
    }

    return 0;
}

#if defined(CONFIG_GVSOC_ISS_SNITCH) && !defined(CONFIG_GVSOC_ISS_SNITCH_FP_SS)
static inline iss_reg_t fp_offload_exec(Iss *iss, iss_insn_t *insn, iss_reg_t pc)
{
    if (iss->snitch & !iss->fp_ss)
    {
        // Skip current instruction dump since it will be dumped by subsystem
        iss->trace.skip_insn_dump = true;

        // Register int destination in scoreboard
        // Scoreboard stall if there's integer operand data dependency.
        if (REG_IN(0) != 0xFF)
        {
            insn->data_arga = REG_GET(0);
        }
        // insn->data_argb = REG_GET(1);

        // Record the memory addess for offloaded load/store instrution,
        // stall the following instruction which gets access to same memory block.
        bool lsu_label = strstr(insn->decoder_item->u.insn.label, "flw")
                    || strstr(insn->decoder_item->u.insn.label, "fsw")
                    || strstr(insn->decoder_item->u.insn.label, "fld")
                    || strstr(insn->decoder_item->u.insn.label, "fsd");
        if (lsu_label)
        {
            iss->mem_map = REG_GET(0) + SIM_GET(0);
            iss->mem_pc = pc;
            iss->exec.trace.msg(vp::Trace::LEVEL_TRACE, "FP instruction memory access address: 0x%llx\n", iss->mem_map);
        }

        // Send an IO request to check whether the subsystem is ready for offloading.
        bool acc_req_ready = iss->check_state(insn);
        iss->exec.trace.msg(vp::Trace::LEVEL_TRACE, "Integer side receives acceleration request handshaking signal: %d\n", acc_req_ready);

        // Not increment pc if there's dependency or stall
        // Implement "return pc" also possible to realize parallelism, can iterate at pc instruction in instr_event,
        // but lose a bit efficiency because the instruction will be unnecessarily decoded every cycle.
        // If not ready, stay at current PC and fetch the same instruction next cycle.
        if (!acc_req_ready)
        {
            iss->exec.trace.msg(vp::Trace::LEVEL_TRACE, "Stall at current instruction\n");
            // Start from offloading handler directly in the next cycle.
            return pc;
        }

        // If ready, send offload request.
        if (acc_req_ready)
        {
            // Pass value related to integer regfile from integer core to subsystem.
            // Store the pointer of integer register file and scoreboard inside the instruction.
            insn->reg_addr = &iss->regfile.regs[0];
            #ifdef CONFIG_GVSOC_ISS_SCOREBOARD
            insn->scoreboard_reg_timestamp_addr = &iss->regfile.scoreboard_reg_timestamp[0];
            #endif

            // Set the integer register to invalid for data dependency, if it's the output of offloading fp instruction.
            if (!insn->out_regs_fp[0] && insn->out_regs[0] != 0xFF)
            {
                #if defined(CONFIG_GVSOC_ISS_SCOREBOARD)
                iss->regfile.scoreboard_reg_valid[insn->out_regs[0]] = false;
                #endif
            }

            // Send out request containing the instruction.
            int stall = iss->handle_req(insn, pc, false);

            iss->exec.trace.msg(vp::Trace::LEVEL_TRACE, "Total number of stall cycles: %d\n", iss->exec.instr_event.stall_cycle_get());
        }
    }
    return iss_insn_next(iss, insn, pc);
}
#endif

    // For integer instructions, check whether all operands are ready before execution.
    // 1. If the memory access address is written by a previous offloaded load/store instruction,
    // check whether that operation has finished. Otherwise, block the integer core.
    // 2. If one of the input and output operand are invalid in regfile.scoreboard_reg_valid, stall at current pc.
    // If all operands are ready, continue to execute.
#if defined(CONFIG_GVSOC_ISS_SNITCH) && !defined(CONFIG_GVSOC_ISS_SNITCH_FP_SS)
static inline iss_reg_t int_offload_exec(Iss *iss, iss_insn_t *insn, iss_reg_t pc)
{
    if (iss->snitch & !iss->fp_ss)
    {
        // Check availability in memory access.
        iss_addr_t mem_map;
        if(!insn->desc->tags[ISA_TAG_FP_OP_ID])
        {
            bool lsu_label = strstr(insn->decoder_item->u.insn.label, "lw")
                    || strstr(insn->decoder_item->u.insn.label, "sw")
                    || strstr(insn->decoder_item->u.insn.label, "ld")
                    || strstr(insn->decoder_item->u.insn.label, "sd");
            if (lsu_label)
            {
                // Get memory address in the load/store instruction
                mem_map = REG_GET(0) + SIM_GET(0);
                iss->decode.trace.msg(vp::Trace::LEVEL_TRACE, "Integer instruction memory access address: 0x%llx\n", mem_map);
                // Check whether this address is within the range of previous and unfinished offloaded memory access.
                // If it's dependent and from the same memory address, stall and check again in the next cycle.
                if (mem_map >= iss->mem_map & mem_map < (iss->mem_map+0x8))
                {
                    return pc;
                }
            }
        }

        // Check availability in register operands.
        if(!insn->desc->tags[ISA_TAG_FP_OP_ID])
        {
            bool src_ready = true;
            bool dst_ready = true;
            bool operands_ready;

            int nb_args = insn->decoder_item->u.insn.nb_args;
            for (int i = 0; i < nb_args; i++)
            {
                iss_decoder_arg_t *arg = &insn->decoder_item->u.insn.args[i];
                iss_insn_arg_t *insn_arg = &insn->args[i];
                if ((arg->type == ISS_DECODER_ARG_TYPE_OUT_REG || arg->type == ISS_DECODER_ARG_TYPE_IN_REG) && (insn_arg->u.reg.index != 0 || arg->flags & ISS_DECODER_ARG_FLAG_FREG))
                {
                    if (arg->type == ISS_DECODER_ARG_TYPE_OUT_REG)
                    {
                        // Check for destination register.
                        #if defined(CONFIG_GVSOC_ISS_SCOREBOARD)
                        dst_ready = dst_ready && iss->regfile.scoreboard_reg_valid[insn->out_regs[arg->u.reg.id]];
                        #endif
                    }
                    else if (arg->type == ISS_DECODER_ARG_TYPE_IN_REG)
                    {
                        // Check for source registers.
                        #if defined(CONFIG_GVSOC_ISS_SCOREBOARD)
                        src_ready = src_ready && iss->regfile.scoreboard_reg_valid[insn->in_regs[arg->u.reg.id]];
                        #endif
                    }
                }
            }
            operands_ready = src_ready & dst_ready;
            iss->decode.trace.msg(vp::Trace::LEVEL_TRACE, "Check whether all operands are ready: %d\n", operands_ready);

            // Stall the stage if we either didn't get all input and output register ready.
            if (!operands_ready)
            {
                return pc;
            }
        }

        return insn->resource_handler(iss, insn, pc);
    }
    return iss_insn_next(iss, insn, pc);

}
#endif

int Decode::decode_insn(iss_insn_t *insn, iss_reg_t pc, iss_opcode_t opcode, iss_decoder_item_t *item)
{
    if (!item->is_active)
        return -1;

    insn->desc = &item->u.insn;
    insn->expand_table = NULL;
    insn->latency = 0;
    insn->resource_id = item->u.insn.resource_id;
    insn->resource_latency = item->u.insn.resource_latency;
    insn->resource_bandwidth = item->u.insn.resource_bandwidth;

    insn->decoder_item = item;
    insn->size = item->u.insn.size;
    insn->nb_out_reg = 0;
    insn->nb_in_reg = 0;
    insn->latency = item->u.insn.latency;

    // Every register slot starts unused (-1). The slots are indexed by the register id
    // of the arguments, not by the argument index, and there are fewer slots than
    // arguments (ISS_MAX_NB_OUT_REGS/ISS_MAX_NB_IN_REGS vs ISS_MAX_DECODE_ARGS), so
    // all of them are reset, whatever the number of arguments.
    memset(insn->out_regs, 0xff, sizeof(insn->out_regs));
    memset(insn->in_regs, 0xff, sizeof(insn->in_regs));

#ifdef CONFIG_GVSOC_ISS_SNITCH
    insn->in_regs_fp[0] = false;
    insn->in_regs_fp[1] = false;
    insn->in_regs_fp[2] = false;
    insn->out_regs_fp[0] = false;
    insn->out_regs_fp[1] = false;
    insn->out_regs_fp[2] = false;
#endif

    for (int i = 0; i < item->u.insn.nb_args; i++)
    {
        iss_decoder_arg_t *darg = &item->u.insn.args[i];
        iss_insn_arg_t *arg = &insn->args[i];
        arg->type = darg->type;
        arg->flags = darg->flags;

        switch (darg->type)
        {
        case ISS_DECODER_ARG_TYPE_IN_REG:
        case ISS_DECODER_ARG_TYPE_OUT_REG:
            arg->u.reg.index = this->decode_info(insn, opcode, &darg->u.reg.info, false);

            if (darg->flags & ISS_DECODER_ARG_FLAG_COMPRESSED)
                arg->u.reg.index += 8;

            if (darg->type == ISS_DECODER_ARG_TYPE_IN_REG)
            {
                if (darg->u.reg.id >= insn->nb_in_reg)
                    insn->nb_in_reg = darg->u.reg.id + 1;

                insn->in_regs[darg->u.reg.id] = arg->u.reg.index;

                if (darg->flags & ISS_DECODER_ARG_FLAG_FREG)
                {
                    insn->in_regs_ref[darg->u.reg.id] = this->iss.regfile.freg_ref(arg->u.reg.index);
                    #ifdef CONFIG_GVSOC_ISS_SNITCH
                    insn->in_regs_fp[darg->u.reg.id] = true;
                    #endif
                }
                else
                {
                    insn->in_regs_ref[darg->u.reg.id] = this->iss.regfile.reg_ref(arg->u.reg.index);
                    #ifdef CONFIG_GVSOC_ISS_SNITCH
                    insn->in_regs_fp[darg->u.reg.id] = false;
                    #endif
                }
            }
            else
            {
                if (darg->u.reg.id >= insn->nb_out_reg)
                    insn->nb_out_reg = darg->u.reg.id + 1;

                if (arg->u.reg.index == 0 && !(darg->flags & ISS_DECODER_ARG_FLAG_FREG)
                     && !(darg->flags & ISS_DECODER_ARG_FLAG_VREG))
                {
                    insn->out_regs[darg->u.reg.id] = ISS_NB_REGS;
                }
                else
                {
                    insn->out_regs[darg->u.reg.id] = arg->u.reg.index;
                }

                if (darg->flags & ISS_DECODER_ARG_FLAG_FREG)
                {
                    insn->out_regs_ref[darg->u.reg.id] = this->iss.regfile.freg_store_ref(arg->u.reg.index);
                    #ifdef CONFIG_GVSOC_ISS_SNITCH
                    insn->out_regs_fp[darg->u.reg.id] = true;
                    #endif
                }
                else
                {
                    if (darg->u.reg.id == 0)
                    {
                        insn->out_regs_ref[darg->u.reg.id] = this->iss.regfile.reg_store_ref(arg->u.reg.index);
                        #ifdef CONFIG_GVSOC_ISS_SNITCH
                        insn->out_regs_fp[darg->u.reg.id] = false;
                        #endif
                    }
                    else
                    {
                        insn->out_regs_ref[darg->u.reg.id] = &null_reg;
                        #ifdef CONFIG_GVSOC_ISS_SNITCH
                        insn->out_regs_fp[darg->u.reg.id] = false;
                        #endif
                    }
                }
            }

            if (darg->type == ISS_DECODER_ARG_TYPE_OUT_REG && darg->u.reg.latency != 0)
            {
                iss_reg_t index;

                // We can stall the next instruction either if latency is superior
                // to 2 (due to number of pipeline stages) or if there is a data
                // dependency

                // Go through the registers and set the handler to the stall handler
                // in case we find a register dependency so that we can properly
                // handle the stall

#if defined(CONFIG_GVSOC_ISS_TIMED)
                // If no dependency was found, apply the one for the pipeline stages
                if (darg->u.reg.latency != 0)
                {
                    insn->stall_handler = insn->handler;
                    insn->stall_fast_handler = insn->fast_handler;
                    insn->handler = this->iss.exec.insn_stalled_callback_get();
                    insn->fast_handler = this->iss.exec.insn_stalled_fast_callback_get();
                }
#endif
            }

            break;

        case ISS_DECODER_ARG_TYPE_UIMM:
            arg->u.uim.value = this->decode_ranges(opcode, &darg->u.uimm.info.u.range_set, darg->u.uimm.is_signed);
            insn->uim[darg->u.uimm.id] = arg->u.uim.value;
            break;

        case ISS_DECODER_ARG_TYPE_SIMM:
            arg->u.sim.value = this->decode_ranges(opcode, &darg->u.simm.info.u.range_set, darg->u.simm.is_signed);
            insn->sim[darg->u.simm.id] = arg->u.sim.value;
            break;

        case ISS_DECODER_ARG_TYPE_INDIRECT_IMM:
            arg->u.indirect_imm.reg_index = this->decode_info(insn, opcode, &darg->u.indirect_imm.reg.info, false);
            if (darg->u.indirect_imm.reg.flags & ISS_DECODER_ARG_FLAG_COMPRESSED)
                arg->u.indirect_imm.reg_index += 8;
            insn->in_regs[darg->u.indirect_imm.reg.id] = arg->u.indirect_imm.reg_index;
            insn->in_regs_ref[darg->u.indirect_imm.reg.id] = this->iss.regfile.reg_ref(arg->u.indirect_imm.reg_index);
            if (darg->u.indirect_imm.reg.id >= insn->nb_in_reg)
                insn->nb_in_reg = darg->u.indirect_imm.reg.id + 1;
            arg->u.indirect_imm.imm = this->decode_info(insn, opcode, &darg->u.indirect_imm.imm.info, darg->u.indirect_imm.imm.is_signed);
            insn->sim[darg->u.indirect_imm.imm.id] = arg->u.indirect_imm.imm;
            break;

        case ISS_DECODER_ARG_TYPE_INDIRECT_REG:
            arg->u.indirect_reg.base_reg_index = this->decode_info(insn, opcode, &darg->u.indirect_reg.base_reg.info, false);
            if (darg->u.indirect_reg.base_reg.flags & ISS_DECODER_ARG_FLAG_COMPRESSED)
                arg->u.indirect_reg.base_reg_index += 8;
            insn->in_regs[darg->u.indirect_reg.base_reg.id] = arg->u.indirect_reg.base_reg_index;
            insn->in_regs_ref[darg->u.indirect_reg.base_reg.id] = this->iss.regfile.reg_ref(arg->u.indirect_reg.base_reg_index);
            if (darg->u.indirect_reg.base_reg.id >= insn->nb_in_reg)
                insn->nb_in_reg = darg->u.indirect_reg.base_reg.id + 1;

            arg->u.indirect_reg.offset_reg_index = this->decode_info(insn, opcode, &darg->u.indirect_reg.offset_reg.info, false);
            if (darg->u.indirect_reg.offset_reg.flags & ISS_DECODER_ARG_FLAG_COMPRESSED)
                arg->u.indirect_reg.offset_reg_index += 8;
            insn->in_regs[darg->u.indirect_reg.offset_reg.id] = arg->u.indirect_reg.offset_reg_index;
            insn->in_regs_ref[darg->u.indirect_reg.offset_reg.id] = this->iss.regfile.reg_ref(arg->u.indirect_reg.offset_reg_index);
            if (darg->u.indirect_reg.offset_reg.id >= insn->nb_in_reg)
                insn->nb_in_reg = darg->u.indirect_reg.offset_reg.id + 1;

            break;

        default:
            break;
        }
    }

    insn->fast_handler = item->u.insn.fast_handler;
    insn->handler = item->u.insn.handler;

#if defined(CONFIG_GVSOC_ISS_RI5KY) || defined(CONFIG_GVSOC_ISS_HWLOOP)
    if (insn->hwloop_handler != NULL)
    {
        iss_reg_t (*hwloop_handler)(Iss *, iss_insn_t *, iss_reg_t pc) = insn->hwloop_handler;
        insn->hwloop_handler = insn->handler;
        insn->handler = hwloop_handler;
        insn->fast_handler = hwloop_handler;
    }
#endif

    this->iss.gdbserver.decode_insn(insn, pc);
    this->iss.exec.decode_insn(insn, pc);

#if defined(CONFIG_GVSOC_ISS_TIMED)
    if (item->u.insn.resource_id != -1)
    {
        insn->resource_handler = insn->handler;
        insn->fast_handler = iss_resource_offload;
        insn->handler = iss_resource_offload;
    }
#endif

    // For floating point instructions, go to offload handler instead of executing directly.
    // Only the integer core offloads, the FP subsystem build does not have the offload path.
#if defined(CONFIG_GVSOC_ISS_SNITCH) && !defined(CONFIG_GVSOC_ISS_SNITCH_FP_SS)
    if (this->iss.snitch & !this->iss.fp_ss)
    {
        insn->resource_handler = insn->handler;
        if(insn->desc->tags[ISA_TAG_FP_OP_ID])
        {
            insn->fast_handler = fp_offload_exec;
            insn->handler = fp_offload_exec;
        }
        else
        {
            insn->fast_handler = int_offload_exec;
            insn->handler = int_offload_exec;
        }
    }
#endif

    insn->is_macro_op = item->u.insn.is_macro_op;

    if (item->u.insn.decode != NULL)
    {
        item->u.insn.decode(&this->iss, insn, pc);
    }

#if defined(CONFIG_GVSOC_ISS_TIMED)
    if (insn->latency)
    {
        insn->stall_handler = insn->handler;
        insn->stall_fast_handler = insn->fast_handler;
        insn->handler = this->iss.exec.insn_stalled_callback_get();
        insn->fast_handler = this->iss.exec.insn_stalled_fast_callback_get();
    }
#endif

    return 0;
}

int Decode::decode_opcode_group(iss_insn_t *insn, iss_reg_t pc, iss_opcode_t opcode, iss_decoder_item_t *item)
{
    iss_opcode_t group_opcode = (opcode >> item->u.group.bit) & ((1ULL << item->u.group.width) - 1);
    iss_decoder_item_t *group_item_other = NULL;

    for (int i = 0; i < item->u.group.nb_groups; i++)
    {
        iss_decoder_item_t *group_item = item->u.group.groups[i];
        if (group_opcode == group_item->opcode && !group_item->opcode_others)
        {
            return this->decode_item(insn, pc, opcode, group_item);
        }
        if (group_item->opcode_others)
            group_item_other = group_item;
    }

    if (group_item_other)
        return this->decode_item(insn, pc, opcode, group_item_other);

    return -1;
}

iss_decoder_item_t *iss_isa_get(Iss *iss)
{
    return __iss_isa_set.isa_set;
}

int Decode::decode_item(iss_insn_t *insn, iss_reg_t pc, iss_opcode_t opcode, iss_decoder_item_t *item)
{
    if (item->is_insn)
        return this->decode_insn(insn, pc, opcode, item);
    else
        return this->decode_opcode_group(insn, pc, opcode, item);
}

int Decode::decode_opcode(iss_insn_t *insn, iss_reg_t pc, iss_opcode_t opcode)
{
    return this->decode_item(insn, pc, opcode, __iss_isa_set.isa_set);
}



static iss_reg_t iss_exec_insn_illegal(Iss *iss, iss_insn_t *insn, iss_reg_t pc)
{
    iss->decode.trace.msg("Executing illegal instruction\n");
    iss->exception.raise(pc, ISS_EXCEPT_ILLEGAL);
    return pc;
}



void Decode::decode_pc(iss_insn_t *insn, iss_reg_t pc)
{
    this->trace.msg("Decoding instruction (pc: 0x%lx)\n", pc);

    iss_opcode_t opcode = insn->opcode;

    this->trace.msg("Got opcode (opcode: 0x%lx)\n", opcode);

    if (this->decode_opcode(insn, pc, opcode))
    {
        this->trace.msg("Unknown instruction\n");
        insn->handler = iss_exec_insn_illegal;
        insn->fast_handler = iss_exec_insn_illegal;
        return;
    }

    insn->opcode = opcode;

    if (iss.trace.insn_trace.get_active() || iss.timing.insn_trace_event.get_event_active())
    {
        insn->saved_handler = insn->handler;
        insn->handler = this->iss.exec.insn_trace_callback_get();
        insn->fast_handler = this->iss.exec.insn_trace_callback_get();
    }
}


iss_reg_t iss_decode_pc_handler(Iss *iss, iss_insn_t *insn, iss_reg_t pc)
{
#if !defined(CONFIG_GVSOC_ISS_TIMED)
    if (!iss->prefetcher.fetch(pc))
    {
        return pc;
    }
#endif

    iss->decode.decode_pc(insn, pc);

    return iss->exec.insn_exec(insn, pc);
}

std::vector<iss_decoder_item_t *> *Decode::get_insns_from_tag(std::string tag)
{
    return __iss_isa_set.tag_insns[tag];
}
