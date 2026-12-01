# SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Germain Haugou (germain.haugou@gmail.com)

"""GVSoC + Verilator integration.

This module provides two reusable classes that any gvrun target can plug
in to drive a Verilator-built RTL design from GVSoC's TimeEngine:

  * :class:`VerilatorControl` — thin wrapper around the C++ ``utils.verilator``
    component, which dlopens a per-design plugin ``.so`` at runtime and
    drives its ``step()`` from a permanent :class:`vp::ClockEvent`. The
    plugin contract is documented in ``verilator_plugin.h``.

  * :class:`VerilatorBoard` — a generic top-level :class:`Component` that
    instantiates one :class:`VerilatorControl`, wires a clock domain to
    it, exposes the ``plugin_path``/``trace_path`` :class:`TargetParameter`
    pair and the options of the RTL simulator (``design``, ``stats``,
    ``time_slice``, ``gui_scopes``, ``exit_signal``), and converts ELF firmwares to verilog
    hex on demand.

Use by any gvrun target via, e.g.:

    from functools import partial
    from utils.verilator import VerilatorBoard

    class Target(gvsoc.runner.Target):
        model = partial(VerilatorBoard, target_name='acu.acu_core_v2')

The target's ``run()`` override must call ``self.model.run_objcopy()``
**after** ``build`` has completed (i.e. before ``super().run()``), so the
``.hex`` files survive any earlier ``clean``.
"""

import os
import shutil
import subprocess

from typing import Annotated

import gvsoc.gui
import gvsoc.systree as st
from config_tree import Config, cfg_field
from gvrun.parameter import TargetParameter
from gvrun.runtime import Runtime


_SOURCES = ['utils/verilator.cpp']


def declare():
    """Register the C++ model of :class:`VerilatorControl` for compilation
    without instantiating it. The components of a target are listed on its
    gvsoc platform, so a target which uses this model only on its RTL
    platform calls this to have it built with the target. Its config header is
    generated with the module, since no instance makes it."""
    st.get_generated_component(list(_SOURCES), [], [], config_classes=[VerilatorControlConfig])


def gvsoc_svsim_plugin():
    """The GVSoC plugin of the gvsoc_svsim RTL simulator, which runs a design
    compiled by gvsoc-elab (the ``design`` option): $GVSOC_SVSIM_PLUGIN, else
    libgvsoc_elab.so in the lib directory next to the gvsoc_svsim (or gvrun)
    found on the PATH. None when there is none."""
    path = os.environ.get('GVSOC_SVSIM_PLUGIN')
    if path:
        return path
    for tool in ('gvsoc_svsim', 'gvrun'):
        exe = shutil.which(tool)
        if exe:
            lib = os.path.join(os.path.dirname(os.path.realpath(exe)), '..', 'lib', 'libgvsoc_elab.so')
            if os.path.exists(lib):
                return os.path.normpath(lib)
    return None


def gvsoc_svsim_setup(board, design, who, build_hint):
    """Make a :class:`VerilatorBoard` run ``design``: a directory compiled by
    gvsoc-elab, on the gvsoc_svsim plugin, or a library (.so) compiled by
    hdlsim2-build --plugin, which is the design and its simulator, unless its
    ``design`` parameter names another one. ``who`` prefixes the errors,
    ``build_hint`` says how to compile the design."""
    design = board.get_parameter('design') or design
    if design is not None and design.endswith('.so'):
        if not os.path.exists(design):
            raise RuntimeError(f'{who}: no compiled design at {design}; build it with: {build_hint}')
        board.set_parameter('plugin_path', os.path.abspath(design))
        # Not read: the library is the design
        board.set_parameter('design', os.path.dirname(os.path.abspath(design)))
        return
    plugin = gvsoc_svsim_plugin()
    if plugin is None or not os.path.exists(plugin):
        raise RuntimeError(
            f'{who}: gvsoc_svsim plugin not found (set GVSOC_SVSIM_PLUGIN, or install the SDK '
            'with gvsoc_svsim: <install>/lib/libgvsoc_elab.so)')
    if design is None:
        raise RuntimeError(f'{who}: no gvsoc_svsim design ({build_hint})')
    if not os.path.isdir(design):
        raise RuntimeError(f'{who}: no compiled design at {design}; build it with: {build_hint}')
    board.set_parameter('plugin_path', plugin)
    board.set_parameter('design', design)


class VerilatorStrConfig(Config):
    """One string of a list option of the verilator control."""

    value: str = cfg_field(default='', desc="String value")


class VerilatorControlConfig(Config):
    """Configuration of the verilator control (utils.verilator).

    Except inject_signals, everything comes from target parameters, binaries
    or run options, which can change from one run to another, hence Runtime.
    """

    plugin_path: Annotated[str, Runtime] = cfg_field(default='', dump=True, desc=(
        "Path of the RTL simulator plugin .so loaded at runtime"
    ))
    trace_path: Annotated[str, Runtime] = cfg_field(default='', dump=True, desc=(
        "VCD/FST trace output path forwarded to the plugin, empty for none"
    ))
    firmwares: Annotated[list[VerilatorStrConfig], Runtime] = cfg_field(default_factory=list,
        desc="Verilog hex firmwares given to the plugin")
    inject_signals: bool = cfg_field(default=False, dump=True, desc=(
        "True to inject the RTL signals into the GVSoC traces"
    ))
    design: Annotated[str, Runtime] = cfg_field(default='', dump=True, desc=(
        "Compiled design the RTL simulator runs, empty for none"
    ))
    stats: Annotated[bool, Runtime] = cfg_field(default=False, dump=True, desc=(
        "True to print the RTL simulator's statistics at the end"
    ))
    time_slice: Annotated[str, Runtime] = cfg_field(default='', dump=True, desc=(
        "Simulated time per step, empty for the default"
    ))
    gui_scopes: Annotated[list[VerilatorStrConfig], Runtime] = cfg_field(default_factory=list,
        desc="Scopes S[:N] of the signals shown in the GUI, empty for all")
    exit_signal: Annotated[str, Runtime] = cfg_field(default='', dump=True, desc=(
        "Signal holding the exit code when the design stops, empty for none"
    ))
    plusargs: Annotated[list[VerilatorStrConfig], Runtime] = cfg_field(default_factory=list,
        desc="Plusargs appended verbatim to the plugin's argv")


def _str_list(values):
    return [VerilatorStrConfig(value=value) for value in values]


class VerilatorControl(st.Component):
    """Bind to the C++ ``utils.verilator`` model that owns the
    :class:`VerilatedContext` and steps the design once per clock cycle."""

    def __init__(self, parent, name, plugin_path=None, firmwares=None, trace_path=None,
                 inject_signals=False, design=None, stats=False, time_slice=None,
                 gui_scopes=None, exit_signal=None):
        """The RTL simulator's options go to the plugin as options, not as
        plusargs (which are the design's): ``design`` (--design=DIR, the
        compiled design, for simulators which load one), ``stats`` (--stats,
        statistics at the end), ``time_slice`` (--slice=T, simulated time
        per step for a host without step_until), ``gui_scopes``
        (--gui-scope=S[:N] each, the signals shown in the GUI) and
        ``exit_signal`` (--exit-signal=NAME, the signal holding the exit code
        when the design stops, for simulators which support it)."""
        config = VerilatorControlConfig(inject_signals=bool(inject_signals), stats=bool(stats))
        super().__init__(parent, name, config=config)
        self.add_sources(list(_SOURCES))
        if plugin_path is not None:
            config.plugin_path = plugin_path
        if firmwares:
            config.firmwares = _str_list(firmwares)
        if trace_path is not None:
            config.trace_path = trace_path
        if design is not None:
            config.design = design
        if time_slice is not None:
            config.time_slice = time_slice
        if gui_scopes:
            config.gui_scopes = _str_list(gui_scopes)
        if exit_signal is not None:
            config.exit_signal = exit_signal

    def get_plusargs(self) -> list[str]:
        """Plusargs given so far to the plugin."""
        return [arg.value for arg in self.get_config().plusargs]

    def set_plusargs(self, plusargs: list[str]):
        """Set the plusargs appended verbatim to the plugin's argv."""
        self.get_config().plusargs = _str_list(plusargs)

    def gen_gui(self, parent_signal):
        # Only emit the SignalGenAll entry when the plugin will actually
        # inject signals. Otherwise the GUI subscribes to a stream that
        # never produces events.
        if not self.get_config().inject_signals:
            return parent_signal
        # SignalGenAll ("type": "all") tells the GUI to listen for trace-
        # creation events under prefix and auto-populate the signal tree
        # at signal_path. We anchor the vp::Signal objects at the model's
        # top (see vl_reg_logical), so trace paths look like
        # "/<rtl-name>" — empty prefix matches them all and empty
        # signal_path drops them at the GUI tree root.
        gvsoc.gui.SignalGenAll(self, parent_signal, signal_path='', prefix='')
        return parent_signal


def elf_to_verilog_hex(elf_path, hex_path, address_offset=0):
    """Write the loadable contents of an ELF as a verilog hex file, like
    ``objcopy -O verilog`` does: one ``@address`` line per section at its load
    address, followed by its bytes, 16 per line.

    ``address_offset`` is added to every address, like ``--change-addresses``.
    """
    from elftools.elf.elffile import ELFFile
    from elftools.common.utils import struct_parse

    with open(elf_path, 'rb') as elf_file, open(hex_path, 'w', newline='') as hex_file:
        elf = ELFFile(elf_file)
        segments = [segment for segment in elf.iter_segments() if segment['p_type'] == 'PT_LOAD']
        contents = []
        # Only the raw section headers are read: pyelftools fails to build the
        # section object of the .riscv.attributes clang generates.
        for index in range(elf['e_shnum']):
            section = struct_parse(elf.structs.Elf_Shdr, elf_file,
                stream_pos=elf['e_shoff'] + index * elf['e_shentsize'])
            if (section['sh_flags'] & 0x2) == 0 or section['sh_type'] == 'SHT_NOBITS' \
                    or section['sh_size'] == 0:
                continue
            # A section is loaded at the physical address of its segment
            address = section['sh_addr']
            for segment in segments:
                if segment['p_vaddr'] <= address and \
                        address + section['sh_size'] <= segment['p_vaddr'] + segment['p_memsz']:
                    address += segment['p_paddr'] - segment['p_vaddr']
                    break
            address += address_offset
            if address < 0:
                raise RuntimeError(
                    f'{elf_path}: address offset {address_offset:#x} moves the section at '
                    f'{section["sh_addr"]:#x} below address 0')
            elf_file.seek(section['sh_offset'])
            contents.append((address, elf_file.read(section['sh_size'])))

        # Sections are written by increasing address, like objcopy does
        for address, data in sorted(contents, key=lambda content: content[0]):
            hex_file.write(f'@{address:08X}\r\n')
            for offset in range(0, len(data), 16):
                line = ' '.join(f'{byte:02X}' for byte in data[offset:offset + 16])
                hex_file.write(line + '\r\n')


class VerilatorBoard(st.Component):
    """Generic single-component board hosting a :class:`VerilatorControl`.

    Parameters
    ----------
    target_name : str
        Chip target name (used by the build system to compile the right
        executable, e.g. ``"acu.acu_core_v2"``).
    objcopy : str, optional
        Path to an ``objcopy`` binary to convert the ELFs to verilog hex
        with. By default the hex files are written by this module, so no
        binutils are needed.
    objcopy_args : list[str], optional
        Extra arguments for the conversion. Typically
        ``['--change-addresses=-0x10000000']`` when the testbench's
        firmware loader expects addresses rebased to its memory base.
        Without ``objcopy``, only ``--change-addresses`` is supported.
    config : optional
        Forwarded to :class:`Component` ``__init__``.
    """

    def __init__(self, parent, name, target_name,
                 objcopy=None, objcopy_args=None, config=None,
                 inject_signals=False):
        if config is not None:
            super().__init__(parent, name, config=config)
        else:
            super().__init__(parent, name)
        self.set_target_name(target_name)

        TargetParameter(
            self, name='plugin_path', value=None, cast=str,
            description='Path to the verilator plugin .so to load at runtime',
        )
        TargetParameter(
            self, name='trace_path', value=None, cast=str,
            description='Optional VCD/FST trace output path forwarded to the plugin',
        )
        TargetParameter(
            self, name='design', value=None, cast=str,
            description='Compiled design the RTL simulator runs (simulators which load one)',
        )
        TargetParameter(
            self, name='stats', value=False, cast=bool,
            description="Print the RTL simulator's statistics at the end",
        )
        TargetParameter(
            self, name='time_slice', value=None, cast=str,
            description='Simulated time per step (e.g. 10us), for plugins stepped without step_until',
        )
        TargetParameter(
            self, name='exit_signal', value=None, cast=str,
            description='Signal holding the exit code when the design stops (simulators which support it)',
        )
        TargetParameter(
            self, name='gui_scopes', value=None, cast=str,
            description='Semicolon-separated scopes S[:N] of the signals shown in the GUI (default: all)',
        )

        # No clock domain — VerilatorControl uses TimeEvent driven by the
        # plugin's reported next-event delta, so it doesn't need a tick
        # source. The plugin owns its own VerilatedContext time, GVSoC
        # advances absolute time by whatever the plugin returns.
        self.verilator = VerilatorControl(self, 'verilator', inject_signals=inject_signals)

        self._objcopy = objcopy
        self._objcopy_args = list(objcopy_args) if objcopy_args else []
        self._firmwares = []
        self.register_binary_handler(self._handle_binary)

    def _handle_binary(self, binary):
        if binary is not None:
            self._firmwares.append(binary)

    def configure(self):
        config = self.verilator.get_config()
        # plugin_path is a runtime requirement only — the per-target SDK
        # build (gvrun ... components) walks the systree without it, so
        # leaving it unset must not raise. If we still don't have one at
        # actual run time the C++ model raises a clear fatal.
        plugin_path = self.get_parameter('plugin_path')
        if plugin_path is not None:
            config.plugin_path = plugin_path
        trace_path = self.get_parameter('trace_path')
        if trace_path is not None:
            config.trace_path = trace_path
        design = self.get_parameter('design')
        if design is not None:
            config.design = design
        if self.get_parameter('stats'):
            config.stats = True
        time_slice = self.get_parameter('time_slice')
        if time_slice is not None:
            config.time_slice = time_slice
        exit_signal = self.get_parameter('exit_signal')
        if exit_signal is not None:
            config.exit_signal = exit_signal
        gui_scopes = self.get_parameter('gui_scopes')
        if gui_scopes:
            config.gui_scopes = _str_list(
                [scope.strip() for scope in gui_scopes.split(';') if scope.strip()])

        # Register the predicted .hex paths *now*. The ELF→hex conversion
        # itself is deferred to :meth:`run_objcopy` because configure()
        # runs before the user's `clean`/`build` commands; producing the
        # actual hex here would get wiped by `clean`. The C++ model
        # gets this (runtime) config field from the run configuration, so it must be
        # set early even though the file doesn't exist yet.
        if self._firmwares:
            config.firmwares = _str_list([elf + '.hex' for elf in self._firmwares])

    def run_objcopy(self):
        """Create the .hex files from the registered ELFs. Must be called
        **after** ``build`` (so the ELF exists on disk) and **before**
        ``super().run()`` launches gvsoc (which reads the hex)."""
        for elf in self._firmwares:
            if elf is None or not os.path.exists(elf):
                continue
            hex_path = elf + '.hex'
            if self._objcopy is None:
                elf_to_verilog_hex(elf, hex_path, self._address_offset())
                continue
            cmd = [self._objcopy, '-O', 'verilog', *self._objcopy_args,
                   elf, hex_path]
            proc = subprocess.run(cmd, text=True, capture_output=True)
            if proc.returncode != 0:
                raise RuntimeError(
                    f'VerilatorBoard: objcopy failed (cmd: {" ".join(cmd)}):\n'
                    f'{proc.stderr}')

    def _address_offset(self):
        offset = 0
        for arg in self._objcopy_args:
            name, _, value = arg.partition('=')
            if name != '--change-addresses' or value == '':
                raise RuntimeError(
                    f'VerilatorBoard: unsupported objcopy argument {arg}, only '
                    '--change-addresses=<offset> is handled without an objcopy binary')
            offset += int(value, 0)
        return offset
