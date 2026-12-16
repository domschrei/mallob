#!/bin/bash

source ../base-build-functions.sh
dirname="kissat"

branchorcommit="302fcabe3bfedb5ddb51aec6daf36b3c1d184f03" # updated 2026-09-02
fetch_and_extract $dirname configure https://github.com/domschrei/kissat/archive/${branchorcommit}.zip
# Niccos Sweep Kissat
# branchorcommit="d4e76a387c93b28bbe84a2db043008e5bc70b185" #FMCAD26 Artifact Commit
# fetch_and_extract $dirname configure https://github.com/nrilu/kissat/archive/${branchorcommit}.zip

echo "[kissat] Building ..."
./configure -O3
make -j
echo "[kissat] Build complete"
