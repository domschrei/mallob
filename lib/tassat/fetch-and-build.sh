#!/bin/bash

# TaSSAT: stochastic local search SAT solver with weight transfer (LiWeT),
# based on YalSAT. (C) 2023 Md Solimul Chowdhury, Cayden Codel, Marijn Heule; MIT license.
#
# TaSSAT's library exports the same symbols as YalSAT (yals_*), which Lingeling links,
# plus some generic names (e.g., "occs", "lits"). We therefore prefix every symbol
# defined in TaSSAT's library with "tassat_", resulting in libtassat.a, and generate
# the corresponding header tassat.h.

source ../base-build-functions.sh
dirname="tassat"

branchorcommit="1df3234e19d040fdc0ec96ad2dae38d42096c6b3" # updated 2026-12-03
fetch_and_extract $dirname configure.sh https://github.com/solimul/tassat/archive/${branchorcommit}.zip

if ! [ -f makefile ] ; then
    ./configure.sh
fi
# Portable build without LTO (LTO objects cannot be post-processed by objcopy)
if grep -qE "^CFLAGS=.*(-march=native|-flto)" makefile ; then
    sed -i 's/ -march=native//; s/ -flto//' makefile
fi
# Never exit the (Mallob) process from within the library
if grep -qE "[^_]exit \([a-z_0-9]*\)" yals.c ; then
    sed -i -E 's/([^_])exit \([a-z_0-9]*\)/\1abort()/g' yals.c
fi

echo "[$dirname] Building ..."
make libyals.a

# Prefix all defined global symbols with "tassat_"
nm -g --defined-only libyals.a | awk 'NF == 3 {print $3}' | sort -u > symbols.txt
awk '{print $1 " tassat_" $1}' symbols.txt > redefine-symbols.txt
objcopy --redefine-syms=redefine-symbols.txt libyals.a libtassat.a
# Header with renamed declarations
sed 's/.*/s\/\\<&\\>\/tassat_\&\/g/' symbols.txt > rename-in-header.sed
sed -f rename-in-header.sed yals.h > tassat.h

# Sanity check: no non-prefixed global symbols may remain
if nm -g --defined-only libtassat.a | awk 'NF == 3 {print $3}' | grep -qv "^tassat_" ; then
    echo "[$dirname] ERROR: non-prefixed symbols remain in libtassat.a"
    exit 1
fi
echo "[$dirname] Build complete"
