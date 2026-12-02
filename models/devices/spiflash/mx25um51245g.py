# SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Germain Haugou (germain.haugou@gmail.com)

"""MX25UM51245G octal SPI NOR flash, driven edge by edge (hyper signature)."""

from typing import Annotated

from config_tree import Config, cfg_field
from gvrun.runtime import Runtime
from gvsoc.systree import Component, SlaveItf


class Mx25um51245gConfig(Config):
    size: int = cfg_field(default=64 * 1024 * 1024, fmt="hex", dump=True,
        desc="Flash size in bytes")
    image: Annotated[str, Runtime] = cfg_field(default=None, dump=True,
        desc="Preload image path; set late by the board")
    # Times in ns, from the datasheet and from measurements on the board
    power_up_ns: int = cfg_field(default=1_500_000, dump=True,
        desc="Time after power-up before the flash accepts a command (tVSL)")
    reset_ns: int = cfg_field(default=40_000, dump=True,
        desc="Recovery of a software reset, the chip select being ignored meanwhile")
    program_byte_ns: int = cfg_field(default=25_000, dump=True,
        desc="Program time of a single byte (tBP)")
    program_base_ns: int = cfg_field(default=20_000, dump=True,
        desc="Program time of several bytes: this plus program_chunk_ns per 16 bytes, at most "
             "program_page_ns")
    program_chunk_ns: int = cfg_field(default=12_000, dump=True,
        desc="Program time of each 16 bytes")
    program_page_ns: int = cfg_field(default=150_000, dump=True,
        desc="Page program time (tPP)")
    erase_4k_ns: int = cfg_field(default=25_000_000, dump=True, desc="4 KB sector erase time")
    erase_64k_ns: int = cfg_field(default=220_000_000, dump=True, desc="64 KB block erase time")
    erase_chip_ns: int = cfg_field(default=150_000_000_000, dump=True, desc="Chip erase time")
    write_cr2_ns: int = cfg_field(default=0, dump=True,
        desc="Write time of the configuration register 2 (volatile, immediate)")


class Mx25um51245g(Component):
    """
    64 MB Macronix octal NOR flash, driven by the controller edge by edge: a chip-select sync,
    then one call per edge, the read data going back on the edges which carry some. It comes up
    in single-line SPI and is switched to octal STR (SOPI) or DTR (DOPI) by its configuration
    register 2. In octal, each command is its opcode followed by its inverse.

    Commands: 06h/04h (write enable/disable), 05h (status read), 71h/72h (configuration register
    2 read/write), 9Fh (ID), 0Ch (fast read, SPI), ECh (octal STR read), EEh (octal DTR read),
    12h (program), 21h/DCh/60h/C7h (erases), 66h/99h (software reset).
    """

    def __init__(self, parent: Component, name: str, config: Mx25um51245gConfig):
        super().__init__(parent, name, config=config)
        self.add_sources(['devices/spiflash/mx25um51245g.cpp'])

    def i_INPUT(self) -> SlaveItf:
        return SlaveItf(self, itf_name='input', signature='hyper')
