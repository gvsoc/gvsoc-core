from __future__ import annotations

from inspect import stack
#
# Copyright (C) 2020 GreenWaves Technologies, SAS, ETH Zurich and University of Bologna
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

import os
from typing_extensions import Any, override
import gvsoc.systree
import gvsoc.systree as st
from gvsoc.systree import Component
from gvsoc.signature import IoV2SingleReq
import gvrun.timing
import os.path
import gvsoc.gui
from gvsoc.gui import Signal
import cpu.iss.isa_gen.isa_riscv_gen
from cpu.iss.isa_gen.isa_gen import Isa
from cpu.iss.isa_gen.isa_riscv_gen import *
from elftools.elf.elffile import *
from gvrun.systree import ExecutableContainer
from cpu.iss_v2.riscv_config import RiscvConfig, RiscvBinaryConfig, RiscvArgConfig

binaries_info = {}



class IssModule:

    def gen(self, iss):
        pass

class Arch(IssModule):
    """Core class of the ISS, derived from IssArch (include/arch.hpp)."""
    def __init__(self, class_name: str='EmptyModule', source: str|None=None):
        self.class_name: str = class_name
        self.source: str|None = source

    def gen(self, iss: Component):
        iss.isa.add_define('CONFIG_GVSOC_ISS_ARCH', self.class_name)
        if self.class_name != 'EmptyModule':
            iss.isa.add_include(f'<cpu/iss_v2/include/cores/{self.class_name.lower()}/{self.class_name.lower()}.hpp>')
            if self.source is not None:
                iss.add_sources([self.source])

class ExecInOrder(IssModule):
    """In-order single-issue execution / commit engine.

    Drives the per-cycle dispatch loop (fetch -> decode -> execute) for
    an in-order, single-issue pipeline and tracks the in-flight insns
    needed to model asynchronous LSU responses and WFI wake-ups.

    Two opt-in features, useful for narrow in-order cores such as
    Ri5ky / CV32E40P, are configurable per core:

    ``scoreboard=True``
        Track live destination-register bits. The dispatcher stalls a
        new insn whose source register set intersects the live mask.
        When paired with :class:`LsuV2`, every load response is staged
        through a single-slot 1-cycle delay (``schedule_scoreboard_release``)
        before the scoreboard bits actually clear — modelling the
        classic load-use stall: a dependent insn dispatched the same
        cycle the response lands still sees the destination as in
        flight. Sets ``CONFIG_GVSOC_ISS_REGFILE_SCOREBOARD``.

    ``inorder_commit=True``
        Enable an in-order commit FIFO so that the simulator's
        instruction trace is dumped strictly in dispatch order, even
        when LSU responses arrive out of program order (``nb_outstanding > 1``
        with mixed latencies) or when independent sync insns dispatch
        while an async load is still in flight. Held async insns are
        appended with ``ready=false``; sync followers dispatched in
        the meantime are appended with ``ready=true`` (their result
        is already in the regfile and their scoreboard bits are
        cleared at dispatch). Each LSU response flips the matching
        entry's ready bit and drains the FIFO from the head while
        heads are ready. Sets ``CONFIG_GVSOC_ISS_EXEC_INORDER_COMMIT``.

    ``issue_window=N``
        Instructions commit in order, as from the scoreboard of an in-order issue,
        out-of-order write-back core: an instruction does not issue while it is N or more
        instructions after the oldest held one (an instruction waiting for a response, e.g.
        a load missing the cache). A held instruction frees its place
        ``issue_window_release`` cycles after it finishes (its commit). Sets
        ``CONFIG_GVSOC_ISS_EXEC_ISSUE_WINDOW``.

    These features compile out cleanly when not requested; cores that
    do not opt in see no overhead and no behavioural change. The
    scoreboard is also left out of an untimed core: it executes each
    instruction to completion before the next one (a held instruction
    holds the core), so it has no dependency to track.
    """
    def __init__(self, class_name:str='ExecInOrder', scoreboard: bool=False,
                 inorder_commit: bool=False, issue_window: int=0,
                 issue_window_release: int=0):
        self.scoreboard = scoreboard
        self.class_name = class_name
        self.inorder_commit = inorder_commit
        self.issue_window = issue_window
        self.issue_window_release = issue_window_release

    @override
    def gen(self, iss: RiscvCommon):
        iss.isa.add_define('CONFIG_GVSOC_ISS_EXEC', self.class_name)
        iss.isa.add_include('<cpu/iss_v2/include/exec/exec_inorder.hpp>')
        iss.isa.add_implem_include('<cpu/iss_v2/include/exec/exec_inorder_implem.hpp>')
        iss.add_sources(['cpu/iss_v2/src/exec/exec_inorder.cpp'])
        if self.scoreboard and iss.timed:
            iss.isa.add_define('CONFIG_GVSOC_ISS_EXEC_SCOREBOARD', '1')
        if self.inorder_commit:
            iss.isa.add_define('CONFIG_GVSOC_ISS_EXEC_INORDER_COMMIT', '1')
        if self.issue_window > 0 and iss.timed:
            iss.isa.add_define('CONFIG_GVSOC_ISS_EXEC_ISSUE_WINDOW', self.issue_window)
            iss.isa.add_define('CONFIG_GVSOC_ISS_EXEC_ISSUE_WINDOW_RELEASE',
                self.issue_window_release)

class Regfile(IssModule):
    def __init__(self, scoreboard: bool=False):
        self.scoreboard = scoreboard

    @override
    def gen(self, iss):
        iss.isa.add_define('CONFIG_GVSOC_ISS_REGFILE', 'Regfile')
        iss.isa.add_include('<cpu/iss_v2/include/regfile.hpp>')
        iss.add_sources(['cpu/iss_v2/src/regfile.cpp'])
        # Untimed cores have no scoreboard, see ExecInOrder
        if self.scoreboard and iss.timed:
            iss.isa.add_define('CONFIG_GVSOC_ISS_REGFILE_SCOREBOARD', '1')

class Csr(IssModule):
    @override
    def gen(self, iss: RiscvCommon):
        iss.isa.add_define('CONFIG_GVSOC_ISS_CSR', 'Csr')
        iss.isa.add_include('<cpu/iss_v2/include/csr.hpp>')
        iss.add_sources(['cpu/iss_v2/src/csr.cpp'])

class Core(IssModule):
    @override
    def gen(self, iss: RiscvCommon):
        iss.isa.add_define('CONFIG_GVSOC_ISS_CORE', 'Core')
        iss.isa.add_include('<cpu/iss_v2/include/core.hpp>')
        iss.add_sources(['cpu/iss_v2/src/core.cpp'])

class Irq(IssModule):
    @override
    def gen(self, iss: RiscvCommon):
        iss.isa.add_define('CONFIG_GVSOC_ISS_IRQ', 'IrqRiscv')
        iss.isa.add_define('CONFIG_GVSOC_ISS_RISCV_EXCEPTIONS', 1)
        iss.isa.add_include('<cpu/iss_v2/include/irq/irq_riscv.hpp>')
        iss.add_sources(['cpu/iss_v2/src/irq/irq_riscv.cpp'])

class IrqExternal(IssModule):
    @override
    def gen(self, iss: RiscvCommon):
        iss.isa.add_define('CONFIG_GVSOC_ISS_IRQ', 'IrqExternal')
        iss.isa.add_include('<cpu/iss_v2/include/irq/irq_external.hpp>')
        iss.add_sources(['cpu/iss_v2/src/irq/irq_external.cpp'])

class PrefetchSingleLine(IssModule):
    def __init__(self, scoreboard: bool=False, size=16):
        self.size = size

    @override
    def gen(self, iss: RiscvCommon):
        iss.isa.add_define('CONFIG_GVSOC_ISS_PREFETCH', 'PrefetchSingleLine')
        iss.isa.add_define('CONFIG_GVSOC_ISS_PREFETCH_SIZE', self.size)
        iss.isa.add_include('<cpu/iss_v2/include/prefetch/prefetch_single_line.hpp>')
        iss.add_sources(['cpu/iss_v2/src/prefetch/prefetch_single_line.cpp'])

class Lsu(IssModule):
    def __init__(self, nb_outstanding: int=1):
        self.nb_outstanding = nb_outstanding

    @override
    def gen(self, iss: RiscvCommon):
        iss.isa.add_define('CONFIG_GVSOC_ISS_LSU', 'Lsu')
        iss.isa.add_define('CONFIG_GVSOC_ISS_LSU_NB_OUTSTANDING', self.nb_outstanding)
        iss.isa.add_include('<cpu/iss_v2/include/lsu.hpp>')
        iss.add_sources(['cpu/iss_v2/src/lsu.cpp'])
        iss.isa.add_implem_include('<cpu/iss_v2/include/lsu_implem.hpp>')

class LsuV2(IssModule):
    """io_v2 LSU variant.

    Drop-in replacement for :class:`Lsu` that wires the ISS ``data`` port
    through the v2 IO protocol (``vp/itf/io_v2.hpp``) instead of v1
    (``vp/itf/io.hpp``). Pass ``modules={'lsu': LsuV2()}`` to
    :class:`Riscv` (or :class:`RiscvCommon`) to switch the core from the
    default v1 LSU to this one.

    Enabling ``LsuV2`` also forces every translation unit of the ISS to
    include ``io_v2.hpp`` (via a conditional in ``types.hpp``), because
    the two protocols share the same ``vp::IoReq`` / ``vp::IoMaster``
    class names and cannot coexist in the same unit.

    Notes
    -----
    - The Ara vector LSU extension is v1-only. Combining it with
      :class:`LsuV2` will not compile. Use the v1 :class:`Lsu` when
      building with Ara.
    - ``syscalls.cpp`` and other users of ``iss.lsu.data`` have been
      guarded with ``#ifdef CONFIG_GVSOC_ISS_LSU_V2`` so they work in
      both modes.
    """
    def __init__(self, nb_outstanding: int=1, width: int=4,
                 class_name: str='LsuV2', nb_outstanding_loads: int=None,
                 in_order: bool=False):
        self.nb_outstanding = nb_outstanding
        # Responses retire in issue order, a response coming back before an
        # older one waits for it
        self.in_order = in_order
        # Loads and atomics to an integer register in flight among the
        # nb_outstanding accesses, all of them by default. Stores and FP loads
        # fill the rest.
        self.nb_outstanding_loads = nb_outstanding if nb_outstanding_loads is None \
            else nb_outstanding_loads
        # Width in bytes of the data port. An access crossing a port-word
        # boundary is split into two serialized beats, so this decides
        # whether an 8-byte FP load is one memory access or two. 4 is the
        # historical value (32-bit port); cores with a 64-bit scalar data
        # path (snitch/spatz) pass 8.
        self.width = width
        self.class_name = class_name

    @override
    def gen(self, iss: RiscvCommon):
        iss.isa.add_define('CONFIG_GVSOC_ISS_LSU', self.class_name)
        iss.isa.add_define('CONFIG_GVSOC_ISS_LSU_V2', '1')
        iss.isa.add_define('CONFIG_GVSOC_ISS_LSU_NB_OUTSTANDING', self.nb_outstanding)
        iss.isa.add_define('CONFIG_GVSOC_ISS_LSU_NB_OUTSTANDING_LOADS',
                           self.nb_outstanding_loads)
        iss.isa.add_define('CONFIG_GVSOC_ISS_LSU_WIDTH', self.width)
        if self.in_order:
            iss.isa.add_define('CONFIG_GVSOC_ISS_LSU_IN_ORDER', '1')
        iss.isa.add_include('<cpu/iss_v2/include/lsu_v2.hpp>')
        iss.add_sources(['cpu/iss_v2/src/lsu_v2.cpp'])
        iss.isa.add_implem_include('<cpu/iss_v2/include/lsu_v2_implem.hpp>')
        # Tell the iss that fetch/data master ports speak the io_v2 protocol
        # so o_FETCH / o_DATA / o_DATA_DEBUG bind with the IoV2SingleReq signature.
        iss._uses_io_v2 = True

class Exception(IssModule):
    @override
    def gen(self, iss: RiscvCommon):
        iss.isa.add_define('CONFIG_GVSOC_ISS_EXCEPTION', 'Exception')
        iss.isa.add_include('<cpu/iss_v2/include/exception.hpp>')
        iss.add_sources(['cpu/iss_v2/src/exception.cpp'])

class Pmp(IssModule):
    @override
    def gen(self, iss: RiscvCommon):
        iss.isa.add_define('CONFIG_GVSOC_ISS_PMP', 'Pmp')
        iss.isa.add_include('<cpu/iss_v2/include/pmp/pmp.hpp>')
        iss.add_sources(["cpu/iss_v2/src/pmp.cpp"])

class PmpEmpty(IssModule):
    @override
    def gen(self, iss: RiscvCommon):
        iss.isa.add_define('CONFIG_GVSOC_ISS_PMP', 'PmpEmpty')
        iss.isa.add_include('<cpu/iss_v2/include/pmp/empty.hpp>')

class Mmu(IssModule):
    """sv39 MMU, walking the page table through the data port.

    ``tlb_entries`` > 0 models the timing of the TLBs of a core like CVA6: one for fetches and
    one for data accesses, of that many entries each (fully associative, tree-PLRU). A
    translation missing them costs a page-table walk of ``walk_cycles`` plus
    ``walk_level_cycles`` per level read, one walk at a time, and sfence.vma holds the next
    walk ``sfence_cycles``.
    """
    def __init__(self, tlb_entries: int=0, walk_cycles: int=0, walk_level_cycles: int=0,
            sfence_cycles: int=0):
        self.tlb_entries = tlb_entries
        self.walk_cycles = walk_cycles
        self.walk_level_cycles = walk_level_cycles
        self.sfence_cycles = sfence_cycles

    @override
    def gen(self, iss: RiscvCommon):
        iss.isa.add_define('CONFIG_GVSOC_ISS_MMU', 'Mmu')
        if self.tlb_entries > 0:
            iss.isa.add_define('CONFIG_GVSOC_ISS_MMU_TLB_ENTRIES', self.tlb_entries)
            iss.isa.add_define('CONFIG_GVSOC_ISS_MMU_WALK_CYCLES', self.walk_cycles)
            iss.isa.add_define('CONFIG_GVSOC_ISS_MMU_WALK_LEVEL_CYCLES', self.walk_level_cycles)
            iss.isa.add_define('CONFIG_GVSOC_ISS_MMU_SFENCE_CYCLES', self.sfence_cycles)
        # Boolean marker for code which must only be compiled when the real MMU is
        # included, like the LSU routing of page-table walk responses
        iss.isa.add_define('CONFIG_GVSOC_ISS_MMU_ENABLED', '1')
        iss.isa.add_include('<cpu/iss_v2/include/mmu/mmu.hpp>')
        iss.add_sources(["cpu/iss_v2/src/mmu.cpp"])
        iss.isa.add_implem_include('<cpu/iss_v2/include/mmu/mmu_implem.hpp>')

class MmuEmpty(IssModule):
    @override
    def gen(self, iss: RiscvCommon):
        iss.isa.add_define('CONFIG_GVSOC_ISS_MMU', 'MmuEmpty')
        iss.isa.add_include('<cpu/iss_v2/include/mmu/empty.hpp>')
        iss.isa.add_implem_include('<cpu/iss_v2/include/mmu/empty_implem.hpp>')

class Offload(IssModule):
    @override
    def gen(self, iss: RiscvCommon):
        iss.isa.add_define('CONFIG_GVSOC_ISS_OFFLOAD', 'Offload')
        iss.isa.add_include('<cpu/iss_v2/include/offload.hpp>')
        iss.add_sources(['cpu/iss_v2/src/offload.cpp'])

class Event(IssModule):
    @override
    def gen(self, iss: RiscvCommon):
        iss.isa.add_define('CONFIG_GVSOC_ISS_EVENT', 'Events')
        iss.isa.add_include('<cpu/iss_v2/include/event/event.hpp>')
        iss.add_sources(['cpu/iss_v2/src/event/event.cpp'])
        iss.isa.add_implem_include('<cpu/iss_v2/include/event/event_implem.hpp>')


class Hwloop(IssModule):
    """Hardware-loop module (CoreV / PULP-style ``Xhwloop``).

    Plug into the ``hwloop`` slot of :class:`Riscv` / :class:`RiscvCommon`
    to enable hardware-loop semantics: each loop has a (start, end,
    count) triple, and after every retired instruction the dispatch
    loop calls ``iss.hwloop.check(pc, next_pc)`` to redirect to the
    loop start when a counter is non-zero.

    Cores that omit this module fall back to the empty slot (``HwloopEmpty``)
    whose ``check()`` is a no-op the compiler eliminates from the
    dispatch hot path.
    """
    def __init__(self, nb_loops: int = 2):
        self.nb_loops = nb_loops

    @override
    def gen(self, iss):
        iss.isa.add_define('CONFIG_GVSOC_ISS_HWLOOP', '1')
        iss.isa.add_define('CONFIG_GVSOC_ISS_HWLOOP_OBJ', 'Hwloop')
        iss.isa.add_define('CONFIG_GVSOC_ISS_NB_HWLOOP', self.nb_loops)
        iss.isa.add_include('<cpu/iss_v2/include/hwloop/hwloop.hpp>')
        iss.add_sources(['cpu/iss_v2/src/hwloop/hwloop.cpp'])
        iss.isa.add_implem_include('<cpu/iss_v2/include/hwloop/hwloop_implem.hpp>')


class RiscvCommon(st.Component):
    """
    Riscv instruction set simulator

    Attributes
    ----------
    isa : str, optional
        A string describing the list of ISA groups that the ISS should simulate (default: "rv32imfc").
    misa : int, optional
        The initial value of the MISA CSR (default: 0).
    first_external_pcer : int, optional
        The index of the first PCER which is retrieved externally (default: 0).
    riscv_dbg_unit : bool, optional
        True if a riscv debug unit should be included, False otherwise (default: False).
    binaries : list, optional
        A list of path to riscv binaries (default: []).
    debug_handler : int, optional
        The address where the core should jump when switching to debug mode (default: 0).
    power_models : dict, optional
        A dictionnay describing all the power models used to estimate power consumption in the ISS (default: {})
    power_models_file : file, optional
        A path to a file describing all the power models used to estimate power consumption in the ISS (default: None)
    regfile_fi: bool, optional
        True if the register files of this core are fault-injected
    prefetcher_fi: bool, optional
        True if the prefetcher buffer of this core is fault-injected
    cluster_id : int, optional
        The cluster ID of the core simulated by the ISS (default: 0).
    """

    def __init__(self,
            parent: Component,
            name: str,
            config: RiscvConfig,
            isa: Isa,
            misa: int|None=None,
            first_external_pcer: int=0,
            riscv_dbg_unit: bool=False,
            binaries: list[str]=[],
            debug_handler: int=0,
            power_models: dict[str,Any]={},
            power_models_file: str=None,
            cluster_id: int=0,
            riscv_exceptions: bool=False,
            core: str='riscv',
            supervisor: bool=False,
            user: bool=False,
            internal_atomics: bool=False,
            timed: bool | None=None,
            scoreboard: bool=False,
            prefetcher_size: int|None=None,
            wrapper: str="pulp/cpu/iss/default_iss_wrapper.cpp",
            memory_star: int|None=None,
            memory_size: int|None=None,
            handle_misaligned: bool=True,
            external_pccr: bool=False,
            custom_sources: bool=False,
            float_lib: str='flexfloat',
            stack_checker: bool=False,
            nb_outstanding: int=1,
            single_regfile: bool=False,
            zfinx: bool=False,
            zdinx: bool=False,
            fp_width: int | None = None,
            regfile_fi: bool=False,
            prefetcher_fi: bool=False,
            modules: dict[str, IssModule] | None = None
        ):

        if misa is None:
           if isa is not None:
               misa = isa.misa
           else:
               misa = 0

        # The compressed FP loads and stores are disabled without F, but the
        # decoder tables still name their handlers, which come from the F
        # header
        if isa is not None and (isa.has_isa('rv32c') or isa.has_isa('rv64c')) \
                and not isa.has_isa('rvf'):
            isa.add_implem_include('<cpu/iss/include/isa/rvf.hpp>')

        super().__init__(parent, name, config=config)

        # Default to v1 IO protocol on the master ports. ``LsuV2.gen()`` flips
        # this to True so o_FETCH / o_DATA / o_DATA_DEBUG bind with the
        # IoV2SingleReq signature.
        self._uses_io_v2: bool = False

        self.isa: Isa = isa

        if not float_lib in ['flexfloat', 'native', 'softfloat']:
            raise RuntimeError(f'Unsupported float lib: {float_lib}')

        self.add_c_flags([f'-DCONFIG_GVSOC_ISS_FLOAT_USE_{float_lib.upper()}=1'])

        # A core that does not handle misaligned accesses traps on them, instead
        # of having the LSU split them into aligned beats.
        if not handle_misaligned:
            self.add_c_flags(['-DCONFIG_GVSOC_ISS_TRAP_MISALIGNED=1'])

        if float_lib == 'softfloat':
            self.add_sources([
                "cpu/iss/softfloat/softfloat_state.cpp",
                "cpu/iss/softfloat/softfloat_raiseFlags.cpp",
                "cpu/iss/softfloat/s_subMagsF32.cpp",
                "cpu/iss/softfloat/s_addMagsF32.cpp",
                "cpu/iss/softfloat/s_subMagsF128.cpp",
                "cpu/iss/softfloat/s_addMagsF128.cpp",
                "cpu/iss/softfloat/s_add128.cpp",
                "cpu/iss/softfloat/s_sub128.cpp",
                "cpu/iss/softfloat/s_normRoundPackToF128.cpp",
                "cpu/iss/softfloat/s_lt128.cpp",
                "cpu/iss/softfloat/s_eq128.cpp",
                "cpu/iss/softfloat/s_countLeadingZeros64.cpp",
                "cpu/iss/softfloat/s_countLeadingZeros32.cpp",
                "cpu/iss/softfloat/s_countLeadingZeros16.cpp",
                "cpu/iss/softfloat/s_countLeadingZeros8.cpp",
                "cpu/iss/softfloat/s_shiftRightJam32.cpp",
                "cpu/iss/softfloat/s_shiftRightJam64.cpp",
                "cpu/iss/softfloat/s_shiftRightJam128.cpp",
                "cpu/iss/softfloat/s_shiftRightJam128Extra.cpp",
                "cpu/iss/softfloat/s_shortShiftLeft128.cpp",
                "cpu/iss/softfloat/s_shortShiftRightJam64.cpp",
                "cpu/iss/softfloat/s_shortShiftRightJam128.cpp",
                "cpu/iss/softfloat/s_shortShiftRightJam128Extra.cpp",
                "cpu/iss/softfloat/s_roundPackToF32.cpp",
                "cpu/iss/softfloat/s_normRoundPackToF32.cpp",
                "cpu/iss/softfloat/s_propagateNaNF128UI.cpp",
                "cpu/iss/softfloat/s_propagateNaNF64UI.cpp",
                "cpu/iss/softfloat/s_propagateNaNF32UI.cpp",
                "cpu/iss/softfloat/s_propagateNaNF16UI.cpp",
                "cpu/iss/softfloat/s_roundPackToF16.cpp",
                "cpu/iss/softfloat/s_roundPackToF64.cpp",
                "cpu/iss/softfloat/s_roundPackToF128.cpp",
                "cpu/iss/softfloat/s_normSubnormalF16Sig.cpp",
                "cpu/iss/softfloat/s_normSubnormalF32Sig.cpp",
                "cpu/iss/softfloat/s_normSubnormalF64Sig.cpp",
                "cpu/iss/softfloat/s_normSubnormalF128Sig.cpp",
                "cpu/iss/softfloat/s_mulAddF32.cpp",
                "cpu/iss/softfloat/s_mulAddF64.cpp",
                "cpu/iss/softfloat/s_mulAddF16.cpp",
                "cpu/iss/softfloat/f32_add.cpp",
                "cpu/iss/softfloat/f64_mulAdd.cpp",
                "cpu/iss/softfloat/f32_mulAdd.cpp",
                "cpu/iss/softfloat/f16_mulAdd.cpp",
                "cpu/iss/softfloat/f128_mul.cpp",
                "cpu/iss/softfloat/f128_add.cpp",
                "cpu/iss/softfloat/f128_sub.cpp",
            ])
            self.add_c_flags(['-DSOFTFLOAT_FAST_INT64=1'])

        # Always there, as in iss v1: native and softfloat only replace some of
        # the operations, the others still go through flexfloat
        self.add_sources([
            "cpu/iss/flexfloat/flexfloat.c",
        ])



        if modules is None:
            modules = {}

        self.modules = modules

        self.add_c_flags(['-DCONFIG_GVSOC_ISS_V2=1'])

        # When not explicitly set, derive the timing model from the
        # hierarchical timing level: only 'functional' disables it ('cycle'
        # snaps to 'timed', the ISS has no finer-grained model).
        if timed is None:
            timed = self.get_timing_level(
                supported=[gvrun.timing.FUNCTIONAL, gvrun.timing.TIMED]) != gvrun.timing.FUNCTIONAL
        self.add_property('timed', timed)
        self.timed: bool = timed

        if timed:
            self.add_c_flags(['-DCONFIG_GVSOC_ISS_TIMED=1'])

        if zfinx or isa.has_extension('zfinx'):
            self.add_c_flags(['-DCONFIG_GVSOC_ISS_ZFINX=1'])

        if zdinx or isa.has_extension('zdinx'):
            self.add_c_flags(['-DCONFIG_GVSOC_ISS_ZDINX=1'])

        if stack_checker:
            # Runtime-declared stack bounds (SEMIHOSTING_GV_STACK_SET): SP
            # writes are checked against them and the stack usage is dumped as
            # a real trace event. See Regfile::stack_set.
            self.add_c_flags(['-DCONFIG_GVSOC_ISS_STACK_CHECKER=1'])
        if regfile_fi:
            self.add_c_flags(['-DCONFIG_REGFILE_FI=1'])

        if prefetcher_fi:
            self.add_c_flags(['-DCONFIG_PREFETCHER_FI=1'])

        fp_size = fp_width if fp_width is not None else  64 if isa.has_isa('rvd') else 32
        self.add_c_flags([f'-DCONFIG_GVSOC_ISS_FP_WIDTH={fp_size}'])

        if modules.get('arch') is None:
            modules['arch'] = Arch()

        if modules.get('exec') is None:
            modules['exec'] = ExecInOrder()

        if modules.get('regfile') is None:
            modules['regfile'] = Regfile()

        if modules.get('csr') is None:
            modules['csr'] = Csr()

        if modules.get('prefetch') is None:
            modules['prefetch'] = PrefetchSingleLine()

        if modules.get('lsu') is None:
            modules['lsu'] = Lsu()

        if modules.get('irq') is None:
            modules['irq'] = Irq()

        if modules.get('core') is None:
            modules['core'] = Core()

        if modules.get('exception') is None:
            modules['exception'] = Exception()

        if modules.get('mmu') is None:
            if config.mmu:
                modules['mmu'] = Mmu()
            else:
                modules['mmu'] = MmuEmpty()

        if modules.get('pmp') is None:
            if config.pmp:
                modules['pmp'] = Pmp()
            else:
                modules['pmp'] = PmpEmpty()

        if modules.get('event') is None:
            modules['event'] = Event()

        for module in self.modules.values():
            module.gen(self)


        # Direct access to a memory array, bypassing the data port
        if config.memory_size != 0:
            if not self._uses_io_v2:
                raise RuntimeError(f'{self.get_path()}: memory_start/memory_size need the '
                    'io_v2 LSU (LsuV2)')
            self.add_c_flags(['-DCONFIG_GVSOC_ISS_MEMORY=1'])

        self.add_sources([
            "cpu/iss_v2/src/iss.cpp",
            "cpu/iss_v2/src/insn_cache.cpp",
            "cpu/iss_v2/src/decode.cpp",
            "cpu/iss_v2/src/trace.cpp",
            "cpu/iss_v2/src/syscalls.cpp",
            "cpu/iss_v2/src/memcheck.cpp",
            "cpu/iss_v2/src/resource.cpp",
            "cpu/iss_v2/src/htif.cpp",
            "cpu/iss_v2/src/gdbserver.cpp",
        ])

        config.misa = misa
        config.has_double = isa.has_isa('rvd')
        config.cluster_id = cluster_id
        config.debug_handler = debug_handler
        config.regfile_fi = regfile_fi
        config.prefetcher_fi = prefetcher_fi
        # The binaries and their HTIF addresses are known at run time, they go
        # to the runtime config
        if binaries is not None:
            for binary in binaries:
                if binary is not None:
                    self.__add_binary(binary)

        self.htif = config.htif
        if config.htif:
            self.add_c_flags(['-DCONFIG_GVSOC_ISS_HTIF=1'])

            if binaries is not None:
                for binary in binaries:
                    self.handle_htif(binary)

        self.add_c_flags([
            "-fno-strict-aliasing",
        ])

        self.add_c_flags([f"-DISS_WORD_{self.isa.word_size}"])

        if binaries is not None:
            for binary in binaries:
                if binary is not None:
                    self.add_executable(ExecutableContainer(binary))

    def __add_binary(self, binary):
        self._component_config.binaries.append(RiscvBinaryConfig(file=binary))

    def set_args(self, args: list[str]):
        """Set the command-line arguments given to the application through HTIF."""
        self._component_config.args = [RiscvArgConfig(value=arg) for arg in args]

    def handle_executable(self, binary):

        # Record the binary; the ISS resolves trace symbols from it lazily at
        # runtime from the ELF binary (no precompute step, no binary-size cap).
        self.__add_binary(binary)

        if self.htif:
            self.handle_htif(binary)

    def handle_htif(self, binary):

        binary_info = binaries_info.get(binary)

        if binary_info is None:
            tohost_addr = None
            fromhost_addr = None
            with open(binary, 'rb') as file:
                elffile = ELFFile(file)
                for section in elffile.iter_sections():
                    if isinstance(section, SymbolTableSection):
                        for symbol in section.iter_symbols():
                            if symbol.name == 'tohost':
                                tohost_addr = symbol.entry['st_value']
                            if symbol.name == 'fromhost':
                                fromhost_addr = symbol.entry['st_value']

            binary_info = [tohost_addr, fromhost_addr]
            binaries_info[binary] = binary_info

        else:
            tohost_addr, fromhost_addr = binary_info

        if fromhost_addr is not None:
            self._component_config.htif_fromhost = fromhost_addr

        if tohost_addr is not None:
            self._component_config.htif_tohost = tohost_addr

    def generate(self, builddir):
        for executable in self.get_executables():
            self.handle_executable(executable.get_binary())

    def gen_gtkw(self, tree, comp_traces):

        if tree.get_view() == 'overview':
            map_file = tree.new_map_file(self, 'core_state')
            map_file.add_value(1, 'CadetBlue', 'ACTIVE')

            tree.add_trace(self, self.name, 'state', '[7:0]', map_file=map_file, tag='overview')

        else:
            tree.add_trace(self, 'irq_enable', 'irq_enable', tag='overview')
            tree.add_trace(self, 'irq_enter', 'irq_enter', tag='overview')
            tree.add_trace(self, 'irq_exit', 'irq_exit', tag='overview')
            tree.add_trace(self, 'pc', 'pc', '[31:0]', tag='pc')
            tree.add_trace(self, 'label', 'label', tag='label')
            tree.add_trace(self, 'func', 'func', tag='debug')
            tree.add_trace(self, 'inline_func', 'inline_func', tag='debug')
            tree.add_trace(self, 'file', 'file', tag='debug')
            tree.add_trace(self, 'line', 'line', '[31:0]', tag='debug')

            tree.begin_group('events')
            tree.add_trace(self, 'cycles', 'pcer_cycles', tag='core_events')
            tree.add_trace(self, 'instr', 'pcer_instr', tag='core_events')
            tree.add_trace(self, 'ld_stall', 'pcer_ld_stall', tag='core_events')
            tree.add_trace(self, 'jmp_stall', 'pcer_jmp_stall', tag='core_events')
            tree.add_trace(self, 'imiss', 'pcer_imiss', tag='core_events')
            tree.add_trace(self, 'ld', 'pcer_ld', tag='core_events')
            tree.add_trace(self, 'st', 'pcer_st', tag='core_events')
            tree.add_trace(self, 'jump', 'pcer_jump', tag='core_events')
            tree.add_trace(self, 'branch', 'pcer_branch', tag='core_events')
            tree.add_trace(self, 'taken_branch', 'pcer_taken_branch', tag='core_events')
            tree.add_trace(self, 'rvc', 'pcer_rvc', tag='core_events')
            tree.add_trace(self, 'ld_ext', 'pcer_ld_ext', tag='core_events')
            tree.add_trace(self, 'st_ext', 'pcer_st_ext', tag='core_events')
            tree.add_trace(self, 'ld_ext_cycles', 'pcer_ld_ext_cycles', tag='core_events')
            tree.add_trace(self, 'st_ext_cycles', 'pcer_st_ext_cycles', tag='core_events')
            tree.add_trace(self, 'tcdm_cont', 'pcer_tcdm_cont', tag='core_events')
            tree.add_trace(self, 'misaligned', 'pcer_misaligned', tag='core_events')
            tree.add_trace(self, 'insn_cont', 'pcer_insn_cont', tag='core_events')
            tree.end_group('events')

    def o_FETCH(self, itf: gvsoc.systree.SlaveItf):
        """Binds the fetch port.

        This port is used for fetching instructions from memory.\n
        It instantiates a port of type vp::IoMaster.\n
        It is mandatory to bind it.\n

        Parameters
        ----------
        slave: gvsoc.systree.SlaveItf
            Slave interface
        """
        # Like the data port below, the fetch unit is a single-req initiator:
        # each line fetch is one request answered by a single-beat response
        # routed back by identity.
        self.itf_bind('fetch', itf,
            signature=IoV2SingleReq() if self._uses_io_v2 else 'io')

    def o_DATA(self, itf: gvsoc.systree.SlaveItf):
        """Binds the data port.

        This port is used for issuing data accesses to the memory.\n
        It instantiates a port of type vp::IoMaster.\n
        It is mandatory to bind it.\n

        Parameters
        ----------
        slave: gvsoc.systree.SlaveItf
            Slave interface
        """
        # SingleReq: the LSU owns its (pooled) request and recovers it on the
        # response by identity, so the data port is a single-req initiator. The
        # class signature also makes the framework insert the single-req-to-beat
        # adapter when this binds to a beat plane (e.g. a KIND_BEAT router), so
        # the LSU's own request never travels downstream — only the adapter's
        # data-less one does — while outstanding accesses still pipeline.
        self.itf_bind('data', itf,
            signature=IoV2SingleReq() if self._uses_io_v2 else 'io')

    def o_MEMINFO(self, itf: gvsoc.systree.SlaveItf):
        """Binds the port giving the core the array of the memory it accesses directly.

        Mandatory when the configuration sets memory_size, see RiscvConfig.memory_start.
        It instantiates a port of type vp::WireMaster<void *>.

        Parameters
        ----------
        itf: gvsoc.systree.SlaveItf
            The meminfo port of the memory, e.g. memory_v3 Memory.i_MEMINFO()
        """
        self.itf_bind('meminfo', itf, signature='wire<void *>')

    def o_DCACHE_CTRL(self, itf: gvsoc.systree.SlaveItf):
        """Binds the control port of the data cache behind the data port.

        Optional, io_v2 LSU only. The core sends on it its fences and fences.i, and the
        writes of RiscvConfig.lsu_dcache_csr (commands of cache/dcache_ctrl.hpp), and a fence
        waits for the cycle at which the stores are written, which the port gives (see
        RiscvConfig.lsu_fence_stall). It instantiates a port of type vp::WireMaster<int64_t>.

        Parameters
        ----------
        itf: gvsoc.systree.SlaveItf
            The control port of the data cache, e.g. cache.wt_dcache WtDcache.i_CTRL()
        """
        self.itf_bind('dcache_ctrl', itf, signature='wire<int64_t>')

    def o_TIME(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('time', itf, signature='wire<uint64_t>')

    def o_FLUSH_CACHE(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('flush_cache_req', itf, signature='wire<bool>')

    def i_FLUSH_CACHE_ACK(self) -> gvsoc.systree.SlaveItf:
            return gvsoc.systree.SlaveItf(self, itf_name='flush_cache_ack', signature='wire<bool>')

    def i_FETCHEN(self) -> gvsoc.systree.SlaveItf:
        """Returns the fetch enable port.

        This can be used to control whether the core should execute instructions or not.\n
        It instantiates a port of type vp::WireSlave<bool>.\n

        Returns
        ----------
        gvsoc.systree.SlaveItf
            The slave interface
        """
        return gvsoc.systree.SlaveItf(self, itf_name='fetchen', signature='wire<bool>')

    def i_ENTRY(self) -> gvsoc.systree.SlaveItf:
        """Returns the boot address port.

        This can be used to set the address of the first instruction to be executed, i.e. when the
        core executes instructions for the first time, or after reset.\n
        It instantiates a port of type vp::WireSlave<uint64_t>.\n

        Returns
        ----------
        gvsoc.systree.SlaveItf
            The slave interface
        """
        return gvsoc.systree.SlaveItf(self, itf_name='bootaddr', signature='wire<uint64_t>')

    def i_IRQ_REQ(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, itf_name='irq_req', signature='wire<int>')

    def o_IRQ_ACK(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('irq_ack', itf, signature=f'wire<int>')

    def i_IRQ(self, irq) -> gvsoc.systree.SlaveItf:

        if irq == 3:
            name = 'msi'
        elif irq == 7:
            name = 'mti'
        elif irq == 11:
            name = 'mei'
        elif irq == 9:
            name = 'sei'
        else:
            name = f'external_irq_{irq}'

        return gvsoc.systree.SlaveItf(self, itf_name=name, signature='wire<bool>')

    def o_OFFLOAD(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('offload', itf, signature=f'wire<IssOffloadInsn<uint{self.isa.word_size}_t>*>')

    def i_OFFLOAD_GRANT(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, itf_name='offload_grant',
            signature=f'wire<IssOffloadInsnGrant<uint{self.isa.word_size}_t>*>')

    def gen_gtkw_conf(self, tree, traces):
        if tree.get_view() == 'overview':
            self.vcd_group(skip=True)
        else:
            self.vcd_group(skip=False)


    @override
    def gen_gui(self, parent_signal: Signal) -> Signal:
        active = gvsoc.gui.Signal(self, parent_signal, name=self.name, path='active_function',
            display=gvsoc.gui.DisplayStringBox(), include_traces=['active_pc', 'binaries'], opened=True)

        gvsoc.gui.Signal(self, active, path='active_pc', groups=['pc'])
        gvsoc.gui.Signal(self, active, path='binaries', groups=['pc'])
        gvsoc.gui.SignalGenFunctionFromBinary(self, active, from_signal='active_pc',
            to_signal='active_function', binaries=['binaries'])

        gvsoc.gui.Signal(self, active, name='label', path='label', groups=['core'], display=gvsoc.gui.DisplayStringBox())
        # gvsoc.gui.Signal(self, active, name='active', path='busy', groups=['core'],
        #     display=gvsoc.gui.DisplayLogicBox('ACTIVE'))
        pc_signal = gvsoc.gui.Signal(self, active, name='PC', path='pc', groups=['pc', 'active'],
            properties={'is_hotspot': True})

        gvsoc.gui.SignalGenFunctionFromBinary(self, active, from_signal='pc',
            to_signal='function', binaries=['binaries'])
        gvsoc.gui.Signal(self, active, name='function', path='function',
            display=gvsoc.gui.DisplayString())

        power_signal = gvsoc.gui.Signal(self, active, name='power', path='power', groups='power',
            required_traces=['static_power_trace', 'dyn_power_trace'], display=gvsoc.gui.DisplayAnalog())
        gvsoc.gui.Signal(self, power_signal, name='dynamic', path='dyn_power_trace', groups='power')
        gvsoc.gui.Signal(self, power_signal, name='static', path='static_power_trace', groups='power')

        # Stack usage curve, dumped by the ISS stack checker when the runtime
        # declares its stacks (gv_stack_set). Max aggregation so short usage
        # peaks stay visible when zoomed out.
        gvsoc.gui.Signal(self, active, name='stack_usage', path='stack_usage',
            groups=['core'], display=gvsoc.gui.DisplayAnalog(aggregation='max'))

        stalls = gvsoc.gui.Signal(self, active, name='events', path="pcer_instr",         display=gvsoc.gui.DisplayPulse(), groups=['stall'])
        gvsoc.gui.Signal(self, stalls, name="cycles",        path="event_cycles",        display=gvsoc.gui.DisplayPulse(), groups=['stall'])
        gvsoc.gui.Signal(self, stalls, name="instr",         path="event_instr",         display=gvsoc.gui.DisplayPulse(), groups=['stall'])
        gvsoc.gui.Signal(self, stalls, name="fetch",         path="event_fetch",         display=gvsoc.gui.DisplayPulse(), groups=['stall'])
        gvsoc.gui.Signal(self, stalls, name="ld_stall",      path="event_ld_stall",      display=gvsoc.gui.DisplayPulse(), groups=['stall'])
        gvsoc.gui.Signal(self, stalls, name="jr_stall",      path="event_jmp_stall",     display=gvsoc.gui.DisplayPulse(), groups=['stall'])
        gvsoc.gui.Signal(self, stalls, name="imiss",         path="event_imiss",         display=gvsoc.gui.DisplayPulse(), groups=['stall'])
        gvsoc.gui.Signal(self, stalls, name="ld",            path="event_ld",            display=gvsoc.gui.DisplayPulse(), groups=['stall'])
        gvsoc.gui.Signal(self, stalls, name="st",            path="event_st",            display=gvsoc.gui.DisplayPulse(), groups=['stall'])
        gvsoc.gui.Signal(self, stalls, name="jump",          path="event_jump",          display=gvsoc.gui.DisplayPulse(), groups=['stall'])
        gvsoc.gui.Signal(self, stalls, name="branch",        path="event_branch",        display=gvsoc.gui.DisplayPulse(), groups=['stall'])
        gvsoc.gui.Signal(self, stalls, name="taken_branch",  path="event_taken_branch",  display=gvsoc.gui.DisplayPulse(), groups=['stall'])
        gvsoc.gui.Signal(self, stalls, name="rvc",           path="event_rvc",           display=gvsoc.gui.DisplayPulse(), groups=['stall'])
        # To be moved to ri5ky
        # gvsoc.gui.Signal(self, stalls, name="ld_ext",        path="event_ld_ext",        display=gvsoc.gui.DisplayPulse(), groups=['stall'])
        # gvsoc.gui.Signal(self, stalls, name="st_ext",        path="event_st_ext",        display=gvsoc.gui.DisplayPulse(), groups=['stall'])
        # gvsoc.gui.Signal(self, stalls, name="ld_ext_cycles", path="event_ld_ext_cycles", display=gvsoc.gui.DisplayPulse(), groups=['stall'])
        # gvsoc.gui.Signal(self, stalls, name="st_ext_cycles", path="event_st_ext_cycles", display=gvsoc.gui.DisplayPulse(), groups=['stall'])
        # gvsoc.gui.Signal(self, stalls, name="tcdm_cont",     path="event_tcdm_cont",     display=gvsoc.gui.DisplayPulse(), groups=['stall'])
        # gvsoc.gui.Signal(self, stalls, name="misaligned",    path="event_misaligned",    display=gvsoc.gui.DisplayPulse(), groups=['stall'])

        lsu = gvsoc.gui.Signal(self, active, name='lsu', path="lsu/addr", groups=['regmap'])
        gvsoc.gui.Signal(self, lsu, "size", path="lsu/size", groups=['regmap'])
        gvsoc.gui.Signal(self, lsu, "is_write", path="lsu/is_write", groups=['regmap'], display=gvsoc.gui.DisplayPulse())
        gvsoc.gui.Signal(self, lsu, "stalled", path="lsu/stalled", groups=['regmap'], display=gvsoc.gui.DisplayPulse())
        gvsoc.gui.Signal(self, lsu, "req_denied", path="lsu/req_denied", groups=['regmap'], display=gvsoc.gui.DisplayPulse())

        regfile = gvsoc.gui.Signal(self, active, name='regfile', groups=['regmap'])
        for id in range(0, 32):
            gvsoc.gui.Signal(self, regfile, f"x{id}", path=f"regfile/x{id}", groups=['regmap'])

        # Flame chart of the function call stack, reconstructed from the pc / jal / jalr / irq
        # traces. Only generated when the gui-threads parameter is set (the runtime must also be
        # built with __GVSOC_GUI__ to emit thread_lifecycle / thread_current for per-thread groups).
        if self.get_parameter('/gui-threads'):
            gvsoc.gui.SignalGenThreads(self, active, 'thread', 'pc', 'active_function', 'function')

        return active

    def gen(self, builddir, installdir):
        self.isa.gen(self, builddir, installdir)

    def prepare_sources(self):
        # The generated ISA files are named from the defines and includes the
        # modules and the constructors of the derived cores add, all done now
        self.add_c_flags([f'--include {self.isa.get_header()}'])
        self.add_sources([self.isa.get_source()])
        super().prepare_sources()



# ISA instances of the generic core, one per ISA string, shared by all the cores
# which have the same ISA.
_riscv_isa_instances: dict[str, Isa] = {}


class Riscv(RiscvCommon):
    """Generic RISC-V core on the io_v2 protocol.

    In-order core of the iss_v2 ISS with machine, supervisor and user modes,
    and the MMU and the PMP when enabled in the configuration. Its fetch and
    data ports speak io_v2 (``IoV2SingleReq``) through :class:`LsuV2`.

    Cores which have the same ISA string share the same generated ISA.

    Parameters
    ----------
    parent: gvsoc.systree.Component
        The parent component where this one should be instantiated.
    name: str
        The name of the component within the parent space.
    config: RiscvConfig
        Core configuration (ISA string, boot address, HTIF, MMU, PMP, ...).
    timed: bool | None
        True if the core should model timing. When None (default), derived
        from the hierarchical timing level (see ``gvrun.timing``).
    binaries: list
        Static binaries simulated by the core, used to get debug symbols in
        instruction traces and, with HTIF, the tohost / fromhost addresses.
    """
    def __init__(self, parent: st.Component, name: str, config: RiscvConfig,
            timed: bool | None=None, binaries: list[str]=[]):

        isa_instance = _riscv_isa_instances.get(config.isa)
        if isa_instance is None:
            # Named differently from the iss v1 instances so that both models can be
            # in the same build with the same ISA string.
            isa_instance = cpu.iss.isa_gen.isa_riscv_gen.RiscvIsa('riscv_v2_' + config.isa,
                config.isa, inc_supervisor=True, inc_user=True)
            _riscv_isa_instances[config.isa] = isa_instance

        modules: dict[str, IssModule] = {
            'exec': ExecInOrder(scoreboard=True),
            'regfile': Regfile(scoreboard=True),
            'prefetch': PrefetchSingleLine(size=64),
            # One access per register-wide load or store
            'lsu': LsuV2(width=isa_instance.word_size // 8),
            'irq': Irq(),
        }

        super().__init__(parent, name, config=config, isa=isa_instance, timed=timed,
            binaries=binaries, modules=modules)

        # The core supports user mode, so that mret/sret fall back to it
        self.add_c_flags(['-DCONFIG_GVSOC_ISS_USER_MODE=1'])
