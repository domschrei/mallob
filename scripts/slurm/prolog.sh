#!/bin/bash

globallogdir=$MALLOB_GLOBALLOGDIR
localtmpdir=$MALLOB_LOCALTMPDIR

>&2 echo "$(date) PROLOG: $globallogdir $localtmpdir"

mkdir -p "$localtmpdir" "$globallogdir"

echo "$(date) PROLOG END"
