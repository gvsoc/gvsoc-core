# SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Germain Haugou (germain.haugou@gmail.com)

"""ATXP032 octal SPI NOR flash, driven edge by edge (hyper signature)."""

from typing import Annotated

from config_tree import Config, cfg_field
from gvrun.runtime import Runtime
from gvsoc.systree import Component, SlaveItf


class Atxp032Config(Config):
    size: int = cfg_field(default=4 * 1024 * 1024, fmt="hex", dump=True,
        desc="Flash size in bytes")
    image: Annotated[str, Runtime] = cfg_field(default=None, dump=True,
        desc="Preload image path; set late by the board")
    power_up_octal_dtr: bool = cfg_field(default=False, dump=True,
        desc="The flash powers up in octal DTR instead of single-line SPI")
    # Busy time of the operations, in ns: those of the RTL model of the flash
    program_byte_ns: int = cfg_field(default=8_000, dump=True,
        desc="Program time per byte; a program takes the smaller of this times its bytes "
             "and the page program time")
    program_page_ns: int = cfg_field(default=1_250_000, dump=True,
        desc="Page program time")
    erase_4k_ns: int = cfg_field(default=35_000_000, dump=True, desc="4 KB block erase time")
    erase_32k_ns: int = cfg_field(default=250_000_000, dump=True, desc="32 KB block erase time")
    erase_64k_ns: int = cfg_field(default=450_000_000, dump=True, desc="64 KB block erase time")
    erase_chip_ns: int = cfg_field(default=3_500_000_000, dump=True, desc="Chip erase time")
    write_status_ns: int = cfg_field(default=200, dump=True,
        desc="Write time of a status register (01h, 31h), not shown as busy")
    write_regs_ns: int = cfg_field(default=10_000, dump=True,
        desc="Write time of the status and control registers (71h)")


class Atxp032(Component):
    """
    4 MB octal NOR flash, driven by the controller edge by edge: a chip-select sync, then one
    call per edge, the read data going back on the edges which carry some. It comes up with all
    its sectors protected, in single-line SPI unless power_up_octal_dtr is set, and is switched
    between SPI and octal (STR or DTR) by its status registers.

    Commands: 0Bh (read array), 02h (program), 20h/52h/D8h/60h/C7h (erases), 06h/04h (write
    enable/disable), 65h/71h (status registers read/write), 05h (status read), 01h/31h (status
    register 1/2 write), 9Fh (ID, in SPI).
    """

    def __init__(self, parent: Component, name: str, config: Atxp032Config):
        super().__init__(parent, name, config=config)
        self.add_sources(['devices/spiflash/atxp032.cpp'])

    def i_INPUT(self) -> SlaveItf:
        return SlaveItf(self, itf_name='input', signature='hyper')
