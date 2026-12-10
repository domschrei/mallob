#!/bin/bash


OUT_DIR=$HOME/PhD/logsntraces/

# INST="$HOME/PhD/instances/sat-and-minisat1m/0225fa9581c622e5abbc8497a97edf4e-fla-qhid-360-4.cnf.xz"
# INST="$HOME/PhD/instances/sat-and-minisat1m/01d037bf22a943430790eedd667f415e-60-128351.cnf.xz"
# INST="$HOME/PhD/instances/sat-and-minisat1m/000a41cdca43be89ed62ea3abf2d0b64-snw_13_9_pre.cnf.xz"
# INST="$HOME/PhD/instances/sat-and-minisat1m/00847fca81490df01b9e239fd6027378-bench_1614.smt2.cnf.xz" #28sec SAT

# difficult "multiplier-circuit-miters" from yalun
# INST="$HOME/PhD/instances/sat26/6ad453d6174581d982c4e75e37a38d79-dobdm_14_1.sanitized.cnf.xz"  #smallest of those from yalun

#SweepResult assertions
# INST="$HOME/PhD/instances/sat26/9fbe200523c648000d71b2c739093aa2-adv_gc_n100_k13_UNSAT_s42.sanitized.cnf.xz"
# INST="$HOME/PhD/instances/sat26/9ef9243ff051b32795890fccd6c3f6b2-sum_of_3_cubes_50_bits_91.cnf.xz" # quick sat
# INST="$HOME/PhD/instances/sat26/8d0d8518a438d93428257d9a38863c3c-as-p31-l12-o9-56.sanitized.cnf.xz" #quick sat
# INST="$HOME/PhD/instances/sat26/1f81f7e009f501014cb23a8c2d41836f-ACG-20-10p1.cnf.xz" #long >90sec
# INST="$HOME/PhD/instances/sat26/30e8b47741a4104c01eeea1d00bbce9e-aes_equiv_encry_3_rounds.debugged.cnf.xz" #>90sec


# INST="$HOME/PhD/instances/tmp2024/12b4a08e412a3bffb513ca65639c7c69-Folkman-175-7416734.sanitized.cnf"
# INST="$HOME/PhD/instances/sat-and-minisat1m/006be0fb3ae0a75aac0e386c2e6c4669-bench_501.smt2.cnf.xz"
# INST="$HOME/PhD/instances/miters/hwmcc12miters/cnf/xits/opt/6s127.cnf.xz" #trickle
INST="$HOME/PhD/instances/miters/hwmcc12miters/cnf/xits/opt/bob12m06.cnf.xz" #few seconds of sweeping

# INST="$HOME/PhD/instances/sat25/d88c6afc13cdad0e2c8371a879692b39-battleship-13-13-unsat.cnf.xz" #suddenly endless
# INST="$HOME/PhD/instances/sat25/0a8a4c28d27228e954354ea0a6e7f16c-sum_of_three_cubes_42_known_representation.cnf.xz"
# INST="$HOME/PhD/instances/sat25/1c30806c5aa9cd54bf823c20fa078243-oddball_26_5_ttf.normalised.cnf.xz"
# INST="$HOME/PhD/instances/sat25/9a839badecb20dcf505ec79eedd3753a-anbul-dated-5-15-u.cnf.xz"
#
# INST="$HOME/PhD/instances/sat26/d9fe50de72fb34ea94518c32d8f3077c-hitag2-7-60-0-0xe8fa35372ed37e2-80.cnf.xz"
# INST="$HOME/PhD/instances/sat26/9fbe200523c648000d71b2c739093aa2-adv_gc_n100_k13_UNSAT_s42.sanitized.cnf.xz"

# INST="$HOME/PhD/instances/sat-and-minisat1m/00be590675417eba2bb2585790ac392d-iso-brn008.shuffled-as.sat05-2933.cnf.xz" #good quick mix
# INST="$HOME/PhD/instances/sat23/28e45a3e488ddac73b6116cc6f3e67e0-g2-T99.2.0.cnf" #big CCC
# INST="$HOME/PhD/instances/sat23/65b1e2253626af4a72b954f8186a5880-hash_table_find_safety_size_10.cnf" #big CCC
# INST="$HOME/PhD/instances/sat23/0982db5b0b15642e79e8242881529b39-REGRandom-K4-L3-Seed15.cnf.xz" #isDestructible problem
# INST="$HOME/PhD/instances/sat-and-minisat1m/0151782431fa0ec1f855523721c52682-58-122783.cnf.xz" #lot of lagging

 # -preprocess-config=config/satwithpre/actors_M_SM_SKM.json
 # -sat-config-files=config/sat/sweeper-longer.json
 # -sweep-max-weak-iters=10
 # -sweep-skip-window=10

FLAGS=(
 -minprocs 4
 -max-lits-per-thread=35000000 
 -pre-cleanup=1
 -seed=110519 
 -os=1
 -jc=2
 -jcup=0.1
 -terminate-abruptly=0
 -trace-dir=$OUT_DIR/traces
 -log=$OUT_DIR/logs/
 -spd=$OUT_DIR/logs/
 -tmp=$OUT_DIR/tmp/
 -mono-app=SATWITHPRE 
 -satsolver=k_
 -preprocess-config=config/satwithpre/actors3/KEM.json
 -sat-config-dirs=config/sat/base/
 -v=3
 -cjc=1
 -spl=4
 -ems=0
 -sweep-max-weak-iters=3
)

echo "${FLAGS[@]}"

#clean old logs and traces
$HOME/PhD/logsntraces/clean.sh
cp -r config/ "$OUT_DIR"

grep "CC=" ./lib/kissat/build/makefile

./scripts/run/mallob_local.sh "${FLAGS[@]}" -mono="$INST" -t=4
