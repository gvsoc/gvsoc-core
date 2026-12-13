#
# Copyright (C) 2020 ETH Zurich and University of Bologna
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#


from typing import Annotated, ClassVar

from config_tree import Config, cfg_field
from gvrun.runtime import Runtime
from vp.power_config import PowerSourceConfig


class RiscvPowerConfig(Config):
    """Named core power sources, typically filled from the core power model
    YAML with vp.power_config.apply_power_yaml. Untouched sources stay
    inert."""

    _defer_parent_init: ClassVar[bool] = True

    stall_first: PowerSourceConfig = cfg_field(default_factory=PowerSourceConfig, desc=(
        "Energy of the first stall cycle of an instruction"
    ))
    stall_next: PowerSourceConfig = cfg_field(default_factory=PowerSourceConfig, desc=(
        "Energy of each following stall cycle"
    ))
    background: PowerSourceConfig = cfg_field(default_factory=PowerSourceConfig, desc=(
        "Core background power (dynamic + leakage)"
    ))


class RiscvVectorUnitConfig(Config):
    """Vector unit of the core, filled by pulp.ara.ara_v2.attach when the core
    has one."""

    _defer_parent_init: ClassVar[bool] = True

    nb_lanes: int = cfg_field(default=0, dump=True, desc=(
        "Number of vector lanes"
    ))
    nb_ipus: int = cfg_field(default=0, dump=True, desc=(
        "Number of integer units, 0 for one per lane"
    ))
    lane_width: int = cfg_field(default=0, dump=True, desc=(
        "Width in bytes of a lane"
    ))
    nb_ports: int = cfg_field(default=0, dump=True, desc=(
        "Number of memory ports of the Spatz vector LSU"
    ))
    nb_outstanding_reqs: int = cfg_field(default=0, dump=True, desc=(
        "Number of outstanding requests per memory port of the Spatz vector LSU"
    ))


class RiscvBinaryConfig(Config):
    """One binary simulated by the core."""

    file: str = cfg_field(default='', desc=(
        "Path of the ELF binary"
    ))


class RiscvArgConfig(Config):
    """One command-line argument given to the application through HTIF."""

    value: str = cfg_field(default='', desc=(
        "Argument"
    ))


class RiscvConfig(Config):
    isa: str = cfg_field(default='rv32imafdc', dump=True, desc=(
        "ISA string of the core"
    ))
    irq: str = cfg_field(default='riscv', dump=True, desc=(
        "Interrupt controller"
    ))
    fetch_enable: bool = cfg_field(default=False, dump=True, desc=(
        "True if the ISS should start executing instructins immediately, False if it will start "
        "after the fetch_enable signal starts it."
    ))
    boot_addr: int = cfg_field(default=0, dump=True, fmt="hex", desc=(
        "Address of the first instruction."
    ))
    hart_id: int = cfg_field(default=0, dump=True, desc=(
        "The core ID of the core simulated by the ISS."
    ))
    htif: bool = cfg_field(default=True, dump=True, desc=(
        "True if the ISS should start executing instructins immediately, False if it will start "
        "after the fetch_enable signal starts it."
    ))
    pmp: bool = cfg_field(default=False, dump=True, desc=(
        "True if the ISS should include the PMP."
    ))
    mmu: bool = cfg_field(default=False, dump=True, desc=(
        "True if the ISS should include the MMU."
    ))
    lsu_hold_on_async: bool = cfg_field(default=False, dump=True, desc=(
        "True if a data access answered asynchronously holds the core until its response "
        "(the response stands for the grant of a core which is only granted such an access "
        "when it completes, like a PULP core behind its demux for anything but the TCDM)."
    ))
    lsu_hold_on_latency: bool = cfg_field(default=False, dump=True, desc=(
        "True if a data access answered at once with a latency also holds the core until "
        "that latency is over, like one answered later with lsu_hold_on_async (RI5CY: the "
        "pipeline waits for the response of any access, an APB register for example)."
    ))
    lsu_store_stall_on_latency: bool = cfg_field(default=False, dump=True, desc=(
        "True if a store answered at once with a latency stalls the core for that latency "
        "and is then over, instead of being held while the core goes on. For a data port "
        "answering a store with the time it waits for room in a store buffer (CVA6 with "
        "cache.wt_dcache), during which the core cannot issue."
    ))
    lsu_fence_stall: int = cfg_field(default=0, dump=True, desc=(
        "Cycles a fence costs once the accesses it waits for are done (CVA6: it flushes the "
        "pipeline at commit). With the dcache_ctrl port bound, a fence also waits for the "
        "cycle at which the stores are written, which the port gives."
    ))
    lsu_dcache_csr: int = cfg_field(default=0, fmt="hex", dump=True, desc=(
        "Address of a CSR whose bit 0 enables the data cache behind the dcache_ctrl port "
        "(CVA6 DCACHE, 0x7C1; it resets to 1). Clearing the bit disables the cache, setting "
        "it again flushes and enables it. 0: no such CSR."
    ))
    irq_latency: int = cfg_field(default=0, dump=True, desc=(
        "Cycles from a change of the interrupt request input to the core seeing it, when it "
        "raises an interrupt (RI5CY behind a registered interrupt controller). A request "
        "removed is seen at once."
    ))
    irq_entry_stall: int = cfg_field(default=0, dump=True, desc=(
        "Cycles taking an interrupt costs on top of the jump to its vector (RI5CY: the pipeline "
        "is flushed). Unlike irq_latency, no instruction executes meanwhile."
    ))
    wfi_wake_stall: int = cfg_field(default=0, dump=True, desc=(
        "Cycles a core asleep in wfi takes to restart once woken (RI5CY: its clock is "
        "enabled again and its pipeline refilled)."
    ))
    mret_stall: int = cfg_field(default=0, dump=True, desc=(
        "Cycles an mret costs on top of the jump to the interrupted code (RI5CY: the pipeline "
        "is flushed)."
    ))
    csr_mstatus_write_stall: int = cfg_field(default=0, dump=True, desc=(
        "Cycles an instruction writing mstatus costs on top of one (RI5CY: 3, the pipeline "
        "is flushed after the write, e.g. for the interrupt enable)."
    ))
    fetch_lookahead: bool = cfg_field(default=False, dump=True, desc=(
        "True if the line which follows the one being executed is fetched while its last "
        "instruction executes, so that a line which takes one cycle to come in costs "
        "nothing and a longer fetch one cycle less (RI5CY: the prefetch buffer asks for "
        "the next word before the decoder needs it; after a jump the target is only asked "
        "for when the jump is taken)."
    ))
    fetch_split_jump_stall: bool = cfg_field(default=False, dump=True, desc=(
        "True if an instruction split over two lines costs one more cycle when both lines are "
        "fetched for it, i.e. when it is reached by a jump (RI5CY: the second line is only asked "
        "for once the first one is in). Reached in sequence, the first line is already there."
    ))
    fetch_line_buffer: bool = cfg_field(default=False, dump=True, desc=(
        "With fetch_lookahead and fetch_split_jump_stall, timing of a core which fetches whole "
        "lines in an L0 buffer (RI5CY with a 128-bit instruction port), for the lines answered "
        "later (cache misses): the line takes one more cycle to get to the core, the next line "
        "is asked for when the fetch reaches the last word of the line (one cycle earlier "
        "when it holds two compressed instructions), and a jump taken while the next line is "
        "on its way waits for it and asks for its target again."
    ))
    fetch_width: int = cfg_field(default=0, dump=True, desc=(
        "Bytes the core gets from its instruction cache per fetch, when narrower than the "
        "prefetch line. With fetch_split_jump_stall, a 32-bit instruction split over two "
        "such words also costs one more cycle when it is reached by a jump, even inside one "
        "line (RI5CY with a 32-bit instruction port: the second word is asked for once the "
        "first is in), but not when reached by the jump back of a hardware loop (the loop "
        "start is prefetched while the loop end is fetched); that jump costs one cycle only "
        "when the loop ends with a compressed instruction in the upper half of a word. "
        "0 (default): the prefetch line size."
    ))
    fetch_ahead_bytes: int = cfg_field(default=0, dump=True, desc=(
        "Bytes a fetch FIFO lets the core fetch ahead of the instruction it decodes, "
        "counted from the fetch word of that instruction (RI5CY with a 32-bit "
        "instruction port: 12, its 4-word FIFO; needs fetch_width). The core fetches one "
        "word per cycle from the cycle a line comes in, and asks for the next line once "
        "its fetch gets there, within these bytes: compressed code runs ahead of it and "
        "hides a few cycles of a fetch, 32-bit code asks for the next line while its "
        "last instruction executes. The rest of the line keeps executing meanwhile. "
        "0 (default): the next line is only asked for when it is needed (or as "
        "fetch_lookahead says)."
    ))
    scoreboard_waw_after_writeback: bool = cfg_field(default=False, dump=True, desc=(
        "True if an instruction which writes a register without reading it does not wait for a "
        "load whose value is already in that register and only waits out its load-use delay "
        "(RI5CY writes back in order: a write after a load is no hazard, only a read waits)."
    ))
    scoreboard_waw_no_stall: bool = cfg_field(default=False, dump=True, desc=(
        "True if an instruction which writes a register without reading it does not wait for "
        "the loads in flight which write it: it takes the register over and their write-back "
        "is dropped (CVA6 pulp-v3, whose scoreboard does not stall on write-after-write)."
    ))
    lsu_misaligned_store_stall: bool = cfg_field(default=False, dump=True, desc=(
        "True if a misaligned store keeps the execute stage one more cycle for its second "
        "half, so the next instruction starts one cycle later (RI5CY: the second access of a "
        "misaligned store is issued from EX while the next instruction waits in ID)."
    ))
    csr_unknown_zero: bool = cfg_field(default=False, dump=True, desc=(
        "A CSR the core does not have reads as 0 and ignores writes, as on "
        "Snitch, instead of a warning."
    ))
    mtvec_writable: bool = cfg_field(default=True, dump=True, desc=(
        "False if software writes to mtvec are ignored, mtvec staying on the 256-byte page of "
        "the boot address (RI5CY built without PULP_SECURE)."
    ))
    lsu_elw_resume_cycles: int = cfg_field(default=-1, dump=True, desc=(
        "Cycles a p.elw event load costs after its response on top of a plain load, whether "
        "the core was clock-gated or not (RI5CY: the event load drops the busy signal and the "
        "pipeline is refilled once it is answered). -1 (default) keeps the older rule: only an "
        "elw which put the core to sleep pays, max(L + 1, 3) - L cycles for a sleep of L cycles."
    ))
    memory_start: int = cfg_field(default=0, dump=True, fmt="hex", desc=(
        "Start address of a memory whose array the core accesses directly, without going "
        "through its data port (io_v2 LSU only, the core meminfo port must be bound to the "
        "memory). Loads and stores to it are then untimed. Used with memory_size."
    ))
    memory_size: int = cfg_field(default=0, dump=True, fmt="hex", desc=(
        "Size of the memory accessed directly, see memory_start. 0 (default) disables the "
        "direct access."
    ))
    power_insn_groups: list[PowerSourceConfig] = cfg_field(default_factory=list, init=False, desc=(
        "Per-instruction-group dynamic energy tables; the list index matches the isa "
        "power group set with set_power_group. Empty = per-instruction power off."
    ))
    power: RiscvPowerConfig = cfg_field(default=None,
        init=False, desc=(
        "Named core power sources (stall_first, stall_next, background). None "
        "(all sources inert) without a power model."
    ))
    misa: int = cfg_field(default=0, init=False, fmt="hex", desc=(
        "Reset value of the misa CSR, set by the core generator from its ISA"
    ))
    has_double: bool = cfg_field(default=False, init=False, desc=(
        "True if the ISA has the D extension, set by the core generator from its ISA"
    ))
    cluster_id: int = cfg_field(default=0, init=False, desc=(
        "Cluster ID of the core, put in the upper bits of mhartid"
    ))
    debug_handler: int = cfg_field(default=0, init=False, fmt="hex", desc=(
        "Address of the debug handler"
    ))
    regfile_fi: bool = cfg_field(default=False, init=False, desc=(
        "True if the register files are fault-injected"
    ))
    prefetcher_fi: bool = cfg_field(default=False, init=False, desc=(
        "True if the prefetcher buffer is fault-injected"
    ))
    vu: RiscvVectorUnitConfig = cfg_field(default_factory=RiscvVectorUnitConfig,
        init=False, desc=(
        "Vector unit, when the core has one"
    ))
    binaries: Annotated[list[RiscvBinaryConfig], Runtime] = cfg_field(default_factory=list,
        init=False, desc=(
        "Binaries simulated by the core, for the debug symbols of the traces"
    ))
    args: Annotated[list[RiscvArgConfig], Runtime] = cfg_field(default_factory=list,
        init=False, desc=(
        "Command-line arguments given to the application through HTIF"
    ))
    htif_tohost: Annotated[int, Runtime] = cfg_field(default=0, init=False, fmt="hex", desc=(
        "Address of the HTIF tohost symbol of the binary, 0 if none"
    ))
    htif_fromhost: Annotated[int, Runtime] = cfg_field(default=0, init=False, fmt="hex", desc=(
        "Address of the HTIF fromhost symbol of the binary, 0 if none"
    ))
