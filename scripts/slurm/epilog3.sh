#!/bin/bash

# Handles both cases, where the "local" storage is
# 1. a true node-local SSD (as with Otus), or
# 2. actually just the shared file system (as with Supermuc)

globallogdir=$MALLOB_GLOBALLOGDIR
outputlogdir=$MALLOB_OUTPUTLOGDIR

if [ -z "$globallogdir" ] || [ -z "$outputlogdir" ]; then
    >&2 echo "ERROR: EPILOG $(hostname): MALLOB_GLOBALLOGDIR or MALLOB_OUTPUTLOGDIR not set"
    exit 0
fi

dest="$outputlogdir/$(basename "$globallogdir")"

fail() {
    >&2 echo "ERROR: EPILOG $(hostname): $1"
    mkdir -p "$dest" && touch "$dest/.movefailed"
}

# Remove leftover shared memory on every node, so the next instance can't pick it up.
# Every rank may do this, repeating it is harmless.
# ASSUMPTION: no other Mallob run sees the same /dev/shm. True for exclusive nodes, and for
# clusters with a private /dev/shm per job (Otus). NOT true for several runs of one job on one node!
rm -rf /dev/shm/edu.kit.iti.mallob*

if [ ! -d "$globallogdir" ]; then
    fail "$globallogdir does not exist"
    exit 0
fi

# The lock is inside the SOURCE directory, so there is exactly one winner per source directory:
# one per node if it is node-local, one overall if it is shared.
# It is never removed, so that late ranks can't start a second move.
if ! mkdir "$globallogdir/.movelock" 2>/dev/null ; then
    if [ ! -d "$globallogdir/.movelock" ]; then fail "cannot create lock in $globallogdir" ; fi
    exit 0
fi

>&2 echo "$(date) EPILOG $(hostname): $globallogdir -> $dest"

if ! mkdir -p "$dest" || ! cd "$globallogdir" ; then
    fail "cannot access $dest or $globallogdir"
    exit 0
fi

# --backup=numbered: if two nodes have a file with the same name, keep both
shopt -s nullglob # empty directories give an empty list
pids=()
for x in * ; do
    if [ -d "$x" ]; then
        mkdir -p "$dest/$x"
        files=("$x"/*)
        if [ ${#files[@]} -eq 0 ]; then continue ; fi
        mv --backup=numbered -t "$dest/$x" -- "${files[@]}" &
    else
        mv --backup=numbered -t "$dest" -- "$x" &
    fi
    pids+=($!)
done

failed=0
for pid in "${pids[@]}"; do
    wait "$pid" || failed=$((failed + 1))
done

if [ $failed -gt 0 ]; then
    fail "$failed move(s) failed, files may remain in $globallogdir"
fi
>&2 echo "$(date) EPILOG $(hostname): done"
exit 0
