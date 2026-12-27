#!/bin/bash
# After a change of data/found-places.tsv or of the scripts: make the rules from 1.0 again, then refresh the table. Settings as in README.md, PYTHON with Capstone.
set -e; cd "$(dirname "$0")"; mkdir -p out; P="${PYTHON:?set PYTHON}"; F=out/flow-1.0.pkl
[ $F -nt object_flow.py ] || "$P" object_flow.py 1.0 $F
"$P" move_lines.py   # stops once if a listed use is gone from the source; if that is right, run this again
"$P" find_position_rules.py $F; "$P" find_features.py; "$P" find_component_rules.py; "$P" make_resolver_rules.py; "$P" version_table.py fill
