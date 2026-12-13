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
 */

#include <vp/vp.hpp>

static inline iss_reg_t get_field(iss_reg_t field, int bit, int width)
{
    // The shift must be done in the register-width type: fields such as the satp
    // PPN are up to 44 bits wide, so "1 << width" with a 32-bit int is undefined
    // behaviour and yields a wrong mask, which breaks the page-table walk once
    // paging is enabled.
    return (field >> bit) & (((iss_reg_t)1 << width) - 1);
}

Mmu::Mmu(Iss &iss)
: iss(iss)
{
    this->iss.traces.new_trace("mmu", &this->trace, vp::DEBUG);

    this->iss.csr.satp.register_callback(std::bind(&Mmu::satp_update, this, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3));

    this->pte_req.set_data((uint8_t *)&this->pte_value.raw);
}

void Mmu::reset(bool active)
{
    if (active)
    {
        this->satp = 0;
        this->mode = MMU_MODE_OFF;
        this->walk_pending = false;
#ifdef CONFIG_GVSOC_ISS_LSU_V2
        this->pte_denied = false;
#endif

        this->tlb_flush();
#ifdef CONFIG_GVSOC_ISS_MMU_TLB_ENTRIES
        this->itlb.flush();
        this->dtlb.flush();
        this->walker_free = 0;
        this->insn_walk_cycles = 0;
#endif
    }
}

bool Mmu::satp_update(iss_insn_t *insn, bool is_write, iss_reg_t &value)
{
    if (this->iss.core.mode_get() == PRIV_S && this->iss.csr.mstatus.tvm)
    {
        this->trace.msg(vp::Trace::LEVEL_DEBUG, "Modifying satp in supervisor mode while TVM is 1\n");
        this->iss.exception.raise(this->iss.exec.current_insn, ISS_EXCEPT_ILLEGAL);
        return false;
    }

#if ISS_REG_WIDTH == 64

    if (is_write)
    {
        iss_reg_t pt_base = get_field(value, 0, 44) << 12;
        iss_reg_t asid = get_field(value, 44, 16);
        iss_reg_t mode = get_field(value, 60, 4);

        if (mode != 0 && mode != MMU_MODE_SV39)
        {
            this->trace.force_warning("Only 39-bit virtual addressing is supported\n");
            return false;
        }

        this->satp = value;
        this->asid = asid;
        this->mode = mode;
        this->pt_base = pt_base;

        if (this->mode == MMU_MODE_SV39)
        {
            this->nb_levels = 3;
            this->pte_size = 8;
            this->vpn_width = 9;
        }

        this->trace.msg(vp::Trace::LEVEL_DEBUG, "Updated SATP (base: 0x%x, asid: %d, mode: %d)\n",
            pt_base, asid, mode);
    }

    // The TLB itself is not flushed (only sfence.vma does it on CVA6), only the translations
    // the model keeps to be fast
    this->tlb_flush();
    this->iss.insn_cache.mode_flush();

    return true;

#else

    this->trace.force_warning("MMU is only supported for 64-bits cores\n");
    return false;

#endif
}

void Mmu::tlb_flush()
{
    for (int i=0; i<MMU_TLB_NB_ENTRIES; i++)
    {
        this->tlb_insn_tag[i] = -1;
        this->tlb_load_tag[i] = -1;
        this->tlb_store_tag[i] = -1;
    }
}

void Mmu::flush(iss_addr_t address, iss_reg_t address_space)
{
    // The functional TLB is flushed entirely, the translations still in the TLB timing model
    // come back without a walk
    this->tlb_flush();

#ifdef CONFIG_GVSOC_ISS_MMU_TLB_ENTRIES
    // The TLB entries of the page, or all of them without an address (the ASID is ignored)
    if (address != 0)
    {
        for (MmuTimedTlb *tlb : {&this->itlb, &this->dtlb})
        {
            int entry;
            while ((entry = tlb->lookup(address)) >= 0)
            {
                tlb->invalidate(entry);
            }
        }
    }
    else
    {
        this->itlb.flush();
        this->dtlb.flush();
    }

    // The walks wait for the flush of the TLBs, which on CVA6 goes through every set of the
    // shared TLB, with or without an address (cva6_shared_tlb.sv)
    int64_t cycles = this->iss.clock.get_cycles();
    this->walker_free = std::max(this->walker_free, cycles) + CONFIG_GVSOC_ISS_MMU_SFENCE_CYCLES;
    this->trace.msg(vp::Trace::LEVEL_DEBUG, "TLB flush (address: 0x%lx, walks from cycle %ld)\n",
        address, this->walker_free);
#endif
}

void Mmu::mode_changed(int old_mode, int new_mode)
{
    if ((old_mode == PRIV_M) != (new_mode == PRIV_M))
    {
        this->tlb_flush();
    }
}

#ifdef CONFIG_GVSOC_ISS_MMU_TLB_ENTRIES
void MmuTimedTlb::flush()
{
    for (int i = 0; i < NB_ENTRIES; i++)
    {
        this->valid[i] = false;
    }
    this->plru = 0;
    this->last = -2;
}

void MmuTimedTlb::invalidate(int entry)
{
    this->valid[entry] = false;
}

int MmuTimedTlb::lookup(iss_addr_t virt_addr)
{
    for (int i = 0; i < NB_ENTRIES; i++)
    {
        if (this->valid[i] && (virt_addr >> (MMU_PGSHIFT + 9 * this->level[i])) == this->vpn[i])
        {
            return i;
        }
    }
    return -1;
}

int MmuTimedTlb::victim()
{
    for (int i = 0; i < NB_ENTRIES; i++)
    {
        if (!this->valid[i])
        {
            return i;
        }
    }
    int node = 1;
    while (node < NB_ENTRIES)
    {
        node = 2 * node + ((this->plru >> node) & 1);
    }
    return node - NB_ENTRIES;
}

void MmuTimedTlb::fill(int entry, iss_addr_t virt_addr, int level)
{
    this->vpn[entry] = virt_addr >> (MMU_PGSHIFT + 9 * level);
    this->level[entry] = level;
    this->valid[entry] = true;
}

void MmuTimedTlb::touch_update(int entry)
{
    this->last = entry;
    if (entry < 0)
    {
        return;
    }
    // The nodes on the way to the entry point away from it
    int node = 1;
    for (int span = NB_ENTRIES / 2; span >= 1; span /= 2)
    {
        int right = (entry & span) != 0;
        if (right)
        {
            this->plru &= ~(1U << node);
        }
        else
        {
            this->plru |= 1U << node;
        }
        node = 2 * node + right;
    }
}

void Mmu::timed_tlb_fill(int index)
{
    bool insn = this->access_type & ACCESS_INSN;
    MmuTimedTlb &tlb = insn ? this->itlb : this->dtlb;
    int *entries = insn ? this->tlb_insn_entry : this->tlb_ls_entry;
    int entry = tlb.lookup(this->current_virt_addr);

    if (entry < 0)
    {
        // The translations of the entry replaced leave the functional TLB
        entry = tlb.victim();
        for (int i = 0; i < MMU_TLB_NB_ENTRIES; i++)
        {
            if (entries[i] == entry)
            {
                entries[i] = -1;
                if (insn)
                {
                    this->tlb_insn_tag[i] = -1;
                }
                else
                {
                    this->tlb_load_tag[i] = -1;
                    this->tlb_store_tag[i] = -1;
                }
            }
        }
        tlb.fill(entry, this->current_virt_addr, this->current_level);

        this->trace.msg(vp::Trace::LEVEL_DEBUG, "TLB miss (%s, virt_addr: 0x%lx, level: %d, "
            "entry: %d)\n", insn ? "insn" : "data", this->current_virt_addr,
            this->current_level, entry);

        this->timed_walk();
    }

    tlb.touch(entry);
    entries[index] = entry;
}

// Charge the walk which ended at the current level, on a leaf or on a fault
void Mmu::timed_walk()
{
    // A walk reads a PTE per level through the D$, once the walk before it and a TLB
    // flush are over (cva6_ptw.sv)
    int64_t cycles = this->iss.clock.get_cycles();
    int64_t start = std::max(cycles, this->walker_free);
    // A non-leaf PTE at the last level leaves current_level at -1
    int level = std::max(this->current_level, 0);
    this->walker_free = start + CONFIG_GVSOC_ISS_MMU_WALK_CYCLES +
        (this->nb_levels - level) * CONFIG_GVSOC_ISS_MMU_WALK_LEVEL_CYCLES;
    int64_t walk = this->walker_free - cycles;

    this->trace.msg(vp::Trace::LEVEL_DEBUG, "Walk (level: %d, walk cycles: %ld)\n",
        this->current_level, walk);

    if (this->access_type & ACCESS_INSN)
    {
        this->insn_walk_cycles += walk;
    }
    else
    {
        this->iss.exec.stall_cycles_inc(walk);
    }
}
#endif

void Mmu::raise_exception()
{
    this->walk_pending = false;

#ifdef CONFIG_GVSOC_ISS_MMU_TLB_ENTRIES
    // The fault comes at the end of the walk, unless the TLB held the translation (a
    // permission fault)
    MmuTimedTlb &tlb = (this->access_type & ACCESS_INSN) ? this->itlb : this->dtlb;
    if (tlb.lookup(this->current_virt_addr) < 0)
    {
        this->timed_walk();
    }
#endif

    // Report the faulting virtual address in both tval registers, the exception
    // will be taken in the mode selected by medeleg.
    this->iss.csr.stval.value = this->current_virt_addr;
    this->iss.csr.mtval.value = this->current_virt_addr;

    if (this->access_type & ACCESS_LOAD)
    {
        this->trace.msg(vp::Trace::LEVEL_DEBUG, "Illegal load access (pc: 0x%lx, 0x%lx)\n",
            this->iss.exec.current_insn, this->current_virt_addr);
        this->iss.exception.raise(this->iss.exec.current_insn, ISS_EXCEPT_LOAD_PAGE_FAULT);
    }
    else if (this->access_type & ACCESS_STORE)
    {
        this->trace.msg(vp::Trace::LEVEL_DEBUG, "Illegal store access (pc: 0x%lx, 0x%lx)\n",
            this->iss.exec.current_insn, this->current_virt_addr);
        this->iss.exception.raise(this->iss.exec.current_insn, ISS_EXCEPT_STORE_PAGE_FAULT);
    }
    else
    {
        this->trace.msg(vp::Trace::LEVEL_DEBUG, "Illegal fetch access (pc: 0x%lx, 0x%lx)\n",
            this->iss.exec.current_insn, this->current_virt_addr);
        this->iss.exception.raise(this->iss.exec.current_insn, ISS_EXCEPT_INSN_PAGE_FAULT);
    }
}

// Process the PTE which was just read and keep walking the page table until a leaf
// or a fault is found. Returns false when the walk completed successfully and the
// TLB has been filled, and true when either an exception was raised or the walk is
// still pending on an asynchronous PTE read.
bool Mmu::walk_continue()
{
    while (1)
    {
        this->trace.msg(vp::Trace::LEVEL_TRACE, "Handle pte (value: 0x%lx)\n", this->pte_value.raw);

        if (!this->pte_value.v || (!this->pte_value.r && this->pte_value.w) ||
            (this->pte_value.raw & MMU_PTE_ATTR) != 0)
        {
            this->trace.msg(vp::Trace::LEVEL_DEBUG, "Illegal pte entry\n");
            this->raise_exception();
            return true;
        }

        if (this->pte_value.r || this->pte_value.x)
        {
            // A leaf has been found

            iss_addr_t phys_base = (this->pte_value.raw & ~MMU_PTE_ATTR) >> MMU_PTE_PPN_SHIFT << MMU_PGSHIFT;

            // In case we are not at the last level, check if we have a misaligned superpage
            if (this->current_level > 0)
            {
                int lower_ppn = get_field(phys_base, MMU_PGSHIFT, this->vpn_width * this->current_level);
                if (lower_ppn != 0)
                {
                    this->trace.msg(vp::Trace::LEVEL_DEBUG, "Found misaligned superpage\n");
                    this->raise_exception();
                    return true;
                }

                int vpn_index = get_field(this->current_virt_addr, MMU_PGSHIFT,
                    this->vpn_width * this->current_level);
                phys_base += (iss_addr_t)vpn_index << MMU_PGSHIFT;
            }

            iss_addr_t virt_base = this->current_virt_addr >> MMU_PGSHIFT << MMU_PGSHIFT;
            iss_addr_t tag = this->current_virt_addr >> MMU_PGSHIFT;
            int index = tag & MMU_TLB_ENTRIES_MASK;
            if (this->access_type & ACCESS_INSN)
            {
                if (!this->pte_value.a || !this->pte_value.x)
                {
                    this->raise_exception();
                    return true;
                }
#ifdef CONFIG_GVSOC_ISS_MMU_TLB_ENTRIES
                this->timed_tlb_fill(index);
#endif

                this->tlb_insn_tag[index] = tag;
                this->tlb_insn_phys_addr[index] = phys_base - virt_base;
            }
            else
            {
                bool is_store = this->access_type & ACCESS_STORE;
                bool is_load = this->access_type & ACCESS_LOAD;
                if (!this->pte_value.a ||
                    (is_load && !this->pte_value.r) ||
                    (is_store && (!this->pte_value.w || !this->pte_value.d)))
                {
                    this->raise_exception();
                    return true;
                }
#ifdef CONFIG_GVSOC_ISS_MMU_TLB_ENTRIES
                this->timed_tlb_fill(index);
#endif

                this->tlb_load_tag[index] = -1;
                this->tlb_store_tag[index] = -1;

                if (this->pte_value.r)
                {
                    this->tlb_load_tag[index] = tag;
                }
                if (this->pte_value.w && this->pte_value.d)
                {
                    this->tlb_store_tag[index] = tag;
                }
                this->tlb_ls_phys_addr[index] = phys_base - virt_base;
                this->tlb_load_use_mem_array[index] =
                    this->tlb_use_mem_array((tag << MMU_PGSHIFT) + phys_base - virt_base);
            }

            this->walk_pending = false;
            return false;
        }
        else
        {
            this->current_level--;
            this->current_vpn_bit -= this->vpn_width;

            if (this->current_level < 0)
            {
                this->raise_exception();
                return true;
            }

            iss_addr_t pte_page = (this->pte_value.raw & ~MMU_PTE_ATTR) >> MMU_PTE_PPN_SHIFT << MMU_PGSHIFT;
            int vpn_index = get_field(this->current_virt_addr, this->current_vpn_bit, this->vpn_width);
            iss_addr_t pte_addr = pte_page + vpn_index*this->pte_size;
            if (this->read_pte(pte_addr))
            {
                // Either the read faulted (exception raised) or it is pending, in
                // both cases the walk is over for now.
                return true;
            }

            // The PTE was read synchronously, loop to process it
        }
    }
}

void Mmu::handle_pte_response()
{
    this->trace.msg(vp::Trace::LEVEL_TRACE, "Received pte response (value: 0x%lx)\n",
        this->pte_value.raw);

#ifdef CONFIG_GVSOC_ISS_LSU_V2
    if (this->pte_req.status == vp::IO_RESP_INVALID)
#else
    if (this->pte_req.status == vp::IO_REQ_INVALID)
#endif
    {
        this->walk_pending = false;
        this->iss.csr.stval.value = this->current_virt_addr;
        this->iss.csr.mtval.value = this->current_virt_addr;
        this->iss.exception.raise(this->iss.exec.current_insn,
            this->access_type & ACCESS_LOAD ? ISS_EXCEPT_LOAD_FAULT :
            this->access_type & ACCESS_STORE ? ISS_EXCEPT_STORE_FAULT : ISS_EXCEPT_INSN_FAULT);
        return;
    }

    // Resume the walk. The core keeps retrying the stalled access and will find the
    // translation in the TLB once the walk is over.
    this->walk_continue();
}

// Read one PTE through the LSU data port. Returns false if the PTE is available
// (synchronous response), and true if an exception was raised or the response is
// pending.
bool Mmu::read_pte(iss_addr_t pte_addr)
{
    this->trace.msg(vp::Trace::LEVEL_TRACE, "Read pte (addr: 0x%lx)\n", pte_addr);

    vp::IoReq *req = &this->pte_req;
    req->prepare();
    req->set_data((uint8_t *)&this->pte_value.raw);
    req->set_addr(pte_addr);
    req->set_size(this->pte_size);
    req->set_opcode(vp::IoReqOpcode::READ);

#ifdef CONFIG_GVSOC_ISS_LSU_V2
    return this->pte_req_status(this->iss.lsu.data.req(req));
#else
    vp::IoReqStatus err = this->iss.lsu.data.req(req);
    if (err == vp::IO_REQ_OK)
    {
        return false;
    }
    else if (err == vp::IO_REQ_INVALID)
    {
        this->walk_pending = false;
        this->iss.csr.stval.value = this->current_virt_addr;
        this->iss.csr.mtval.value = this->current_virt_addr;
        this->iss.exception.raise(this->iss.exec.current_insn,
            this->access_type & ACCESS_LOAD ? ISS_EXCEPT_LOAD_FAULT :
            this->access_type & ACCESS_STORE ? ISS_EXCEPT_STORE_FAULT : ISS_EXCEPT_INSN_FAULT);
        return true;
    }
    else
    {
        // The response is asynchronous, the walk will be resumed when it is
        // received, through the LSU response callback.
        return true;
    }
#endif
}

#ifdef CONFIG_GVSOC_ISS_LSU_V2
bool Mmu::pte_req_status(vp::IoReqStatus status)
{
    if (status == vp::IO_REQ_DONE)
    {
        if (this->pte_req.status == vp::IO_RESP_INVALID)
        {
            this->walk_pending = false;
            this->iss.csr.stval.value = this->current_virt_addr;
            this->iss.csr.mtval.value = this->current_virt_addr;
            this->iss.exception.raise(this->iss.exec.current_insn,
                this->access_type & ACCESS_LOAD ? ISS_EXCEPT_LOAD_FAULT :
                this->access_type & ACCESS_STORE ? ISS_EXCEPT_STORE_FAULT : ISS_EXCEPT_INSN_FAULT);
            return true;
        }
        return false;
    }
    else if (status == vp::IO_REQ_DENIED)
    {
        // The read is sent again when the LSU port fires retry(), and the walk resumes from
        // there
        this->pte_denied = true;
        return true;
    }
    else
    {
        // The response is asynchronous, the walk will be resumed when it is
        // received, through the LSU response callback.
        return true;
    }
}

bool Mmu::pte_retry()
{
    if (!this->pte_denied) return false;

    // Send the read again now, the port may accept it only during this call
    vp::IoReqStatus status = this->iss.lsu.data.req(&this->pte_req);
    if (status == vp::IO_REQ_DENIED) return true;

    this->pte_denied = false;
    if (!this->pte_req_status(status))
    {
        // The PTE is there, continue the walk
        this->walk_continue();
    }
    return true;
}
#endif

// Start a page-table walk for the given virtual address. Returns false when the
// walk completed synchronously and the TLB has been filled, and true when an
// exception was raised or the walk is pending.
bool Mmu::walk_pgtab(iss_addr_t virt_addr)
{
    this->trace.msg(vp::Trace::LEVEL_TRACE, "Page-table walk (virt_addr: 0x%lx)\n", virt_addr);

    this->walk_pending = true;
    this->current_virt_addr = virt_addr;
    this->current_level = this->nb_levels - 1;
    this->current_vpn_bit = MMU_PGSHIFT + this->current_level * this->vpn_width;

    int vpn_index = get_field(virt_addr, this->current_vpn_bit, this->vpn_width);
    iss_addr_t pte_addr = this->pt_base + vpn_index*this->pte_size;

    if (this->read_pte(pte_addr))
    {
        return true;
    }

    return this->walk_continue();
}


bool Mmu::virt_to_phys_miss(iss_addr_t virt_addr, iss_addr_t &phys_addr, bool &use_mem_array)
{
    this->trace.msg(vp::Trace::LEVEL_TRACE, "Handling miss (virt_addr: 0x%lx)\n", virt_addr);

    int mode = this->iss.core.mode_get();
    if (this->iss.csr.mstatus.mprv && !(this->access_type & ACCESS_INSN))
    {
        mode = this->iss.csr.mstatus.mpp;
    }

    iss_addr_t tag = virt_addr >> MMU_PGSHIFT;
    int index = tag & MMU_TLB_ENTRIES_MASK;
    iss_addr_t page_virt_addr = tag << MMU_PGSHIFT;

    if (mode == PRIV_M || this->mode == MMU_MODE_OFF)
    {
        phys_addr = virt_addr;

#ifdef CONFIG_GVSOC_ISS_MMU_TLB_ENTRIES
        // Not translated: no TLB entry
        if (this->access_type & ACCESS_INSN)
        {
            this->tlb_insn_entry[index] = -1;
        }
        else
        {
            this->tlb_ls_entry[index] = -1;
        }
#endif
        if (this->access_type & ACCESS_INSN)
        {
            this->tlb_insn_phys_addr[index] = 0;
            this->tlb_insn_tag[index] = tag;
        }
        else
        {
            this->tlb_ls_phys_addr[index] = 0;
            this->tlb_load_tag[index] = tag;
            this->tlb_load_use_mem_array[index] = this->tlb_use_mem_array(page_virt_addr);
            this->tlb_store_tag[index] = tag;
            use_mem_array = this->tlb_load_use_mem_array[index];
        }
        return false;
    }

    if (this->walk_pending)
    {
        // A walk is already in progress on an asynchronous PTE read. The core keeps
        // retrying the access until the walk fills the TLB or raises an exception.
        return true;
    }

    if (this->walk_pgtab(virt_addr))
    {
        return true;
    }

    // The walk completed synchronously, the TLB now contains the translation unless
    // the access rights do not match the access, in which case an exception was
    // raised.
    if (this->access_type & ACCESS_INSN)
    {
        phys_addr = virt_addr + this->tlb_insn_phys_addr[index];
    }
    else
    {
        phys_addr = virt_addr + this->tlb_ls_phys_addr[index];
        use_mem_array = this->tlb_load_use_mem_array[index];
    }
    return false;
}
