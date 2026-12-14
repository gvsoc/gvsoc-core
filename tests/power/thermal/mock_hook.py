#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Deterministic external solver for the two-memory testbench."""

import argparse
import json
import math
from pathlib import Path

parser = argparse.ArgumentParser()
parser.add_argument('--phase', required=True)
for name in ('request', 'response', 'config'):
    parser.add_argument('--' + name, required=True, type=Path)
args = parser.parse_args()
request = json.loads(args.request.read_text())
settings = json.loads(args.config.read_text())
assert request['protocol'] == {'name': 'gvsoc-power-hook', 'version': 1}
assert request['phase'] == args.phase
assert request['temperature_unit'] == 'celsius'
start, end = (request['window'][k] for k in ('start_ps', 'end_ps'))
samples = request['components']
updates = []
if args.phase == 'init':
    assert start == end == 0 and not samples
    updates = [{'path': path, 'temperature_c': 25, 'voltage_v': 1.2}
               for path in ('/mem0', '/mem1')]
elif end > start:
    hot, idle = samples
    assert (hot['path'], idle['path']) == ('/mem0', '/mem1')
    for point in samples:
        assert point['scope'] == 'subtree'
        assert math.isclose(point['total_w'], point['leakage_w'] + point['dynamic_w'])
    assert idle['temperature_c'] == 25 and idle['dynamic_w'] == 0
    assert math.isclose(idle['leakage_w'], 0.001)
    assert hot['temperature_c'] == (settings['hot_c'] if start else 25)
    assert math.isclose(hot['leakage_w'], 0.001 + 0.002 * (hot['temperature_c'] - 25))
    if not start:
        assert hot['dynamic_w'] > 0
        # Partial updates retain the previous temperature of every other domain.
        updates = [{'path': '/mem0', 'temperature_c': settings['hot_c']}]
else:
    assert args.phase == 'final' and not samples

if args.phase == 'final':
    print(f'final thermal window {start}..{end} ps')

response = {k: request[k] for k in ('protocol', 'phase', 'temperature_unit')}
response['temperatures'] = updates
args.response.write_text(json.dumps(response) + '\n')
