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

#pragma once

#include <vp/vp.hpp>

#define MMU_TLB_NB_ENTRIES 256
#define MMU_TLB_ENTRIES_MASK 0xff

#define MMU_PGSHIFT 12

#define MMU_MODE_OFF  0
#define MMU_MODE_SV39 8

#define MMU_PTE_ATTR  0xFFC0000000000000

#define MMU_PTE_PPN_SHIFT 10

struct Pte
{
    union
    {
        struct
        {
            unsigned int v: 1;
            unsigned int r: 1;
            unsigned int w: 1;
            unsigned int x: 1;
            unsigned int u: 1;
            unsigned int g: 1;
            unsigned int a: 1;
            unsigned int d: 1;
        };
        iss_reg_t raw;
    };
};

#ifdef CONFIG_GVSOC_ISS_MMU_TLB_ENTRIES
// Timing model of a small fully-associative TLB, with tree-PLRU replacement, an invalid entry
// being taken first (CVA6's ITLB and DTLB, cva6_tlb.sv). It only tells which translations a
// core like CVA6 holds: the functional TLB of the Mmu keeps a translation only while its entry
// is here, so that a translation missing it costs a page-table walk.
class MmuTimedTlb
{
public:
    static constexpr int NB_ENTRIES = CONFIG_GVSOC_ISS_MMU_TLB_ENTRIES;
    static_assert((NB_ENTRIES & (NB_ENTRIES - 1)) == 0 && NB_ENTRIES <= 32,
        "The TLB timing model needs a power of 2 of at most 32 entries");

    void flush();
    void invalidate(int entry);
    // Entry translating virt_addr, -1 if none
    int lookup(iss_addr_t virt_addr);
    // Entry to replace
    int victim();
    // The entry now translates the page of virt_addr at this level (0: 4 KB page)
    void fill(int entry, iss_addr_t virt_addr, int level);
    // Marks an access to the entry, -1 being no entry. Called on every access hitting the
    // functional TLB: only a change of entry updates the replacement state.
    inline void touch(int entry)
    {
        if (unlikely(entry != this->last))
        {
            this->touch_update(entry);
        }
    }

private:
    void touch_update(int entry);

    iss_addr_t vpn[NB_ENTRIES];
    int level[NB_ENTRIES];
    bool valid[NB_ENTRIES];
    // Tree nodes in heap order from 1, a bit set when the victim is in the right subtree
    uint32_t plru;
    int last;
};
#endif

class Mmu
{
public:
    Mmu(Iss &iss);

    void start() {}
    void stop() {}
    void reset(bool active);

    inline bool insn_virt_to_phys(iss_addr_t virt_addr, iss_addr_t &phys_addr);
    // Translation of a fetch address without any side effect (no walk, no TLB update): true
    // if it is not known without a walk
    inline bool insn_virt_to_phys_probe(iss_addr_t virt_addr, iss_addr_t &phys_addr);
    inline bool load_virt_to_phys(iss_addr_t virt_addr, iss_addr_t &phys_addr, bool &use_mem_array);
    inline bool store_virt_to_phys(iss_addr_t virt_addr, iss_addr_t &phys_addr, bool &use_mem_array);
    bool virt_to_phys_miss(iss_addr_t virt_addr, iss_addr_t &phys_addr, bool &use_mem_array);
    // True if the physical page at phys_page is in the memory accessed directly
    inline bool tlb_use_mem_array(iss_addr_t phys_page);

    bool satp_update(iss_insn_t *insn, bool is_write, iss_reg_t &value);
    // sfence.vma
    void flush(iss_addr_t address, iss_reg_t address_space);
    // The functional TLB holds translations for one privilege mode: M-mode accesses are not
    // translated
    void mode_changed(int old_mode, int new_mode);

#ifdef CONFIG_GVSOC_ISS_MMU_TLB_ENTRIES
    // Cycles of the page-table walks of fetches not accounted yet: the fetch unit takes them
    // into its timing
    int64_t insn_walk_cycles = 0;
#endif

    // Called by the LSU when the response of an asynchronous PTE read is received,
    // to resume the page-table walk.
    void handle_pte_response();

#ifdef CONFIG_GVSOC_ISS_LSU_V2
    // Called by the LSU when its port fires retry(), to send again a denied PTE read.
    // Returns true if a PTE read was denied, false if the retry is not for the MMU.
    bool pte_retry();
#endif

    // Request used for reading the page-table entries through the LSU data port. The
    // LSU response callback compares against it to route the response back to the MMU.
    vp::IoReq pte_req;

private:
    // Drops the translations of the functional TLB
    void tlb_flush();
#ifdef CONFIG_GVSOC_ISS_MMU_TLB_ENTRIES
    // The walk for the access found its leaf at current_level: the translation goes into the
    // TLB timing model, through a walk if it was not there, and the functional TLB entry at
    // index is tied to its entry
    void timed_tlb_fill(int index);
    void timed_walk();
    MmuTimedTlb itlb;
    MmuTimedTlb dtlb;
    // Entry of the timing model each functional entry belongs to, -1 for none
    int tlb_insn_entry[MMU_TLB_NB_ENTRIES];
    int tlb_ls_entry[MMU_TLB_NB_ENTRIES];
    // Cycle the walker is free from: the walks are done one after the other, and after the
    // flush of the TLBs an sfence.vma starts
    int64_t walker_free;
#endif
    bool read_pte(iss_addr_t pte_addr);
#ifdef CONFIG_GVSOC_ISS_LSU_V2
    // Handles the status of a PTE read sent with io_v2. Same return value as read_pte.
    bool pte_req_status(vp::IoReqStatus status);
    // True while the PTE read is denied, waiting for the LSU port to fire retry()
    bool pte_denied;
#endif
    bool walk_pgtab(iss_addr_t virt_addr);
    bool walk_continue();
    void raise_exception();

    Iss &iss;
    vp::Trace trace;
    iss_reg_t satp;
    iss_reg_t pt_base;
    iss_reg_t asid;
    iss_reg_t mode;
    int nb_levels;
    int pte_size;
    int vpn_width;
    iss_addr_t tlb_insn_tag[MMU_TLB_NB_ENTRIES];
    iss_addr_t tlb_insn_phys_addr[MMU_TLB_NB_ENTRIES];

    iss_addr_t tlb_load_tag[MMU_TLB_NB_ENTRIES];
    iss_addr_t tlb_load_use_mem_array[MMU_TLB_NB_ENTRIES];
    iss_addr_t tlb_store_tag[MMU_TLB_NB_ENTRIES];
    iss_addr_t tlb_ls_phys_addr[MMU_TLB_NB_ENTRIES];

    int current_level;
    int current_vpn_bit;
    iss_addr_t current_virt_addr;
    Pte pte_value;
    int access_type;

    // True while a page-table walk is in progress, waiting for an asynchronous PTE
    // read. The stalled access is retried by the core until the walk fills the TLB
    // or raises an exception.
    bool walk_pending;
};
