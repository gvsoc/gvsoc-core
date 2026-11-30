# SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Germain Haugou (germain.haugou@gmail.com)

from config_tree import Config, cfg_field
from gvsoc.systree import Component, SlaveItf


class HyperCsDemuxConfig(Config):
    nb_cs: int = cfg_field(default=2, dump=True, desc="Number of chip selects")


class HyperCsDemux(Component):
    """The devices sharing a HyperBus / OctoSPI bus, one per chip select.

    The edges of the bus (hyper signature) go to the device whose chip select
    is low, and what this device answers goes back to the interface. A chip
    select can be left without device.
    """

    def __init__(self, parent: Component, name: str, config: HyperCsDemuxConfig):
        super().__init__(parent, name, config=config)
        self.add_sources(['devices/hyperbus/hyper_cs_demux.cpp'])

    def i_INPUT(self) -> SlaveItf:
        return SlaveItf(self, itf_name='input', signature='hyper')

    def o_CS(self, cs: int, itf: SlaveItf):
        self.itf_bind(f'cs_{cs}', itf, signature='hyper')
