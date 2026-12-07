#!/bin/bash

# Usage: gratchk_sat.sh <cnf-file> <model-file> <output-file>
# Runs GRATchk (located next to this script) in SAT mode and writes its output to <output-file>.
# GRATchk exits with code 0 even if it rejects the model; the caller must check
# <output-file> for the line "s VERIFIED SAT".

"$(dirname "$0")/gratchk" sat "$1" "$2" > "$3" 2>&1
