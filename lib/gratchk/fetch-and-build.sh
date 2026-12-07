#!/bin/bash

# GRATchk by Peter Lammich: a formally verified (Isabelle/HOL -> Standard ML) checker for
# SAT and UNSAT certificates. Mallob uses its "sat" mode to verify satisfying assignments
# found during real-time checking with the (non-incremental) ImpCake programs.
# Sources: IsaFOL repository, folder GRAT/gratchk/code. Building requires the MLton compiler;
# if no `mlton` is found on the PATH, a pre-built MLton release is fetched into this directory.

source ../base-build-functions.sh
dirname="gratchk"

commit="6978ce418b72a7e3d51b26319db6df26bfbad6e5" # IsaFOL master as of 2023-10-27 (checked 2026-12-07)
srcfiles="Makefile README.md Unsynchronized.sml bin_reader.sml dimacs_parser.sml gratchk.mlb gratchk.sml gratchk_export.sml"

mkdir -p src
for f in $srcfiles; do
    if [ ! -f src/$f ]; then
        echo "[$dirname] Fetching $f ..."
        curl -fsSL -o src/$f "https://bitbucket.org/isafol/isafol/raw/${commit}/GRAT/gratchk/code/$f"
    fi
done

# Locate or fetch the MLton compiler
mlton="mlton"
if ! command -v mlton > /dev/null; then
    mltonversion="20241230"
    case "$(uname -m)" in
        x86_64) mltonpkg="mlton-${mltonversion}-1.amd64-linux.ubuntu-20.04_static" ;;
        aarch64|arm64) mltonpkg="mlton-${mltonversion}-1.arm64-linux.ubuntu-22.04-arm_static" ;;
        *) echo "[$dirname] No MLton found and no pre-built MLton available for $(uname -m)"; exit 1 ;;
    esac
    if [ ! -x mlton/bin/mlton ]; then
        echo "[$dirname] No MLton found - fetching $mltonpkg ..."
        curl -fL -o mlton.tgz "https://github.com/MLton/mlton/releases/download/on-${mltonversion}-release/${mltonpkg}.tgz"
        rm -rf mlton $mltonpkg
        tar xzf mlton.tgz
        mv $mltonpkg mlton
        rm mlton.tgz
    fi
    mlton="$(pwd)/mlton/bin/mlton"
fi

echo "[$dirname] Building ..."
cd src
"$mlton" -verbose 1 -default-type int64 -output gratchk gratchk.mlb
cd ..
echo "[$dirname] Build complete"

if ! [ -z "$1" ]; then
    echo "[$dirname] cp src/gratchk gratchk_sat.sh $1/"
    cp src/gratchk gratchk_sat.sh "$1/"
fi
