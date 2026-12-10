# SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Germain Haugou (germain.haugou@gmail.com)

"""io_v2 N-to-1 mux with one outstanding request (PULP lint_mux)."""

from __future__ import annotations

from config_tree import Config, cfg_field
from gvsoc.systree import Component, SlaveItf
from gvsoc.signature import IoV2SingleReq


class LintMuxConfig(Config):
    """Configuration of the io_v2 lint mux.

    Attributes
    ----------
    nb_inputs : int
        Number of input ports, arbitrated round robin.
    """

    nb_inputs: int = cfg_field(default=2, dump=True, desc=(
        "Number of input ports, arbitrated round robin"))


class LintMux(Component):
    """N-to-1 mux holding one request until its response (PULP lint_mux).

    A round-robin arbiter grants one input; the mux forwards its request and
    takes no other until the response comes back, then takes the next one in
    the cycle of that response. The inputs therefore share one request per
    round trip of the output, unlike a router, which pipelines them.

    Requests are denied and the elected input retried, in the pattern of
    ``log_ico_v2``: the inputs must re-issue inside ``retry()``. The output
    may answer DONE with a latency (the mux is busy for that many cycles, at
    least one), GRANTED (busy until its ``resp()``) or DENIED (the input
    keeps the mux and re-issues first on the output's ``retry()``).
    """

    def __init__(self, parent: Component, name: str, config: LintMuxConfig):
        super().__init__(parent, name, config=config)
        self.add_sources(['interco/lint_mux_v2.cpp'])

    def i_INPUT(self, id: int) -> SlaveItf:
        """Input port ``id``, in [0, nb_inputs)."""
        return SlaveItf(self, f'input_{id}', signature=IoV2SingleReq())

    def o_OUTPUT(self, itf: SlaveItf):
        """The output port."""
        self.itf_bind('output', itf, signature=IoV2SingleReq())
