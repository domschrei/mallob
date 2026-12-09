#!/bin/bash

set -e

testcount=1

MPIOPTS="--oversubscribe" # for OpenMPI, by default
if [ ! -z "$mpiimpl" ] && [ "$mpiimpl" != "openmpi" ]; then
    MPIOPTS="" # for other MPI implementations
fi

source $(dirname "$0")/systest_commons.sh

mkdir -p .api/jobs.0/
mkdir -p .api/jobs.0/{in,out,introduced}/
cleanup
rm -f _systest.* 2>/dev/null

glucose=""
if [ x$GLUCOSE == x1 ]; then
    glucose="g"
fi

function announce_suite() {
    echo ""
    print_separator
    echo "\"$1\" test suite"
}

function test_mono() {
    announce_suite mono

    for slv in kcl${glucose} ; do

        instancefile="instances/r3unsat_250.cnf"
        test 16 -t=1 -mono=$instancefile -satsolver=$slv -assertresult=UNSAT -s=0.05 $@

        instancefile="instances/r3sat_300.cnf"
        test 1 -t=1 -mono=$instancefile -satsolver=$slv -assertresult=SAT $@
        test 1 -t=4 -mono=$instancefile -satsolver=$slv -assertresult=SAT $@
        test 4 -t=2 -mono=$instancefile -satsolver=$slv -assertresult=SAT $@

        instancefile="instances/r3unsat_300.cnf"
        test 1 -t=1 -mono=$instancefile -satsolver=$slv -assertresult=UNSAT $@
        test 1 -t=4 -mono=$instancefile -satsolver=$slv -assertresult=UNSAT $@
        test 4 -t=2 -mono=$instancefile -satsolver=$slv -assertresult=UNSAT $@
    done
}

function test_scheduling() {
    announce_suite sched

    for lbc in 4 8; do
        for slv in l${glucose}ck; do
            # 8 jobs (4 SAT, 4 UNSAT)
            for c in {1..4}; do
                introduce_job sat-$c instances/r3sat_300.cnf
                introduce_job unsat-$c instances/r3unsat_300.cnf
            done
            test 10 -c=1 -t=2 -ajpc=$lbc -J=8 -satsolver=$slv -checkjsonresults $@
        done
    done
}

function test_dry_scheduling() {
    announce_suite drysched

    t=1
    for i in {1..400}; do
        # wallclock limit, arrival, dependencies, application
        wclimit=1.5s arrival=$t application=SAT introduce_job dummy-$i instances/r3sat_200.cnf
        t=$(echo "$t+0.1"|bc -l)
    done
    echo "400 jobs set up."
    test 32 -c=1 -J=400 -v=4 -t=1 $@
}

function test_job_streamer() {
    announce_suite stream

    > .job-desc-template
    for f in instances/r3{sat,unsat}_{200,300}.cnf; do
        echo $f >> .job-desc-template
    done
    echo '{"priority":{"type":"constant","params":[1]},"maxdemand":{"type":"constant","params":[0]},"wallclock-limit":{"type":"constant","params":[10]},"arrival":{"type":"constant","params":[0]},"burstsize":{"type":"constant","params":[1]}}' > .client-template

    test 16 -v=4 -t=1 -J=60 -ajpc=3 -ljpc=6 -job-template=templates/job-template.json \
    -client-template=.client-template -job-desc-template=.job-desc-template $@
}

function test_incremental() {
    announce_suite inc

    for test in entertainment08 roverg10 transportg29 ; do
        introduce_incremental_job $test 
        test 2 -c=1 -t=2 -satsolver=CL -J=1 -incrementaltest $@
    done
}

function test_many_incremental() {
    announce_suite manyinc

    for i in {1..10}; do
        introduce_incremental_job entertainment08
    done
    test 4 -c=1 -t=2 -satsolver=CL -J=10 -ajpc=1 -incrementaltest $@
}

function test_oscillating() {
    announce_suite osc

    # Generate periodic "disturbance" jobs
    t=4
    n=0
    RANDOM=1
    app=SAT
    while [ $t -le 60 ]; do
        # wallclock limit of 4s, arrival @ t
        wclimit=4s arrival=$t application=$app \
        maxdemand=$(($RANDOM % 7 + 1)) introduce_job disturb-$t instances/r3unknown_10k.cnf
        t=$((t+8))
        n=$((n+1))
    done
    # Generate actual jobs
    arrival=0 application=$app priority=0.4 introduce_job unsat-main-1 instances/r3unsat_300.cnf
    arrival=15 application=$app priority=0.3 introduce_job unsat-main-2 instances/r3unsat_300.cnf
    arrival=30 application=$app priority=0.2 introduce_job sat-main-3 instances/r3sat_300.cnf
    arrival=45 application=$app priority=0.1 introduce_job sat-main-4 instances/r3sat_300.cnf
    test 16 -t=1 -c=1 -J=$((n+4)) -satsolver=kcl${glucose} -checkjsonresults $@
}

function test_oscillating_ontheflycheck() {
    announce_suite oscontheflycheck

    if [ ! -f build/iimpcheck_parse -o ! -f build/iimpcheck_check -o ! -f build/iimpcheck_confirm ]; then
        error "ImpCheck executable(s) (iimpcheck_*) not present at ./build/ - cannot run this test."
    fi

    # Generate periodic "disturbance" jobs
    t=4
    n=0
    RANDOM=1
    app=SAT
    while [ $t -le 90 ]; do
        # wallclock limit of 4s, arrival @ t
        wclimit=4s arrival=$t application=$app \
        maxdemand=$(($RANDOM % 7 + 1)) introduce_job disturb-$t instances/r3unknown_10k.cnf
        t=$((t+8))
        n=$((n+1))
    done
    # Generate actual jobs
    arrival=0 application=$app priority=0.4 introduce_job unsat-main-1 instances/r3unsat_300.cnf
    arrival=15 application=$app priority=0.3 introduce_job unsat-main-2 instances/r3unsat_300.cnf
    arrival=30 application=$app priority=0.2 introduce_job sat-main-3 instances/r3sat_300.cnf
    arrival=45 application=$app priority=0.1 introduce_job sat-main-4 instances/r3sat_300.cnf
    test 16 -t=1 -c=1 -J=$((n+4)) -satsolver='ck+(c)*' -checkjsonresults -otfc=1 -otfci=1 -jc=2 $@
}

function test_incremental_scheduling() {
    announce_suite incsched

    for test in entertainment08 roverg10 transportg29 towers05 ; do
        introduce_incremental_job $test
    done
    test 8 -t=1 -c=1 -satsolver=CL -J=4 -incrementaltest $@
}

function test_certified_unsat() {
    announce_suite certunsat

    test_cert_unsat 2 instances/r3unsat_200.cnf -assertresult=UNSAT $@
    test_cert_unsat 2 instances/r3sat_200.cnf -assertresult=SAT $@
    test_cert_unsat 8 instances/r3unsat_250.cnf -assertresult=UNSAT -t=2 $@
}

# On-the-fly checking with the incremental ImpCheck programs (-otfci=1), which also check
# models, and with the verified ImpCake programs (-otfci=0), where GRATchk checks models.
function test_ontheflycheck() {
    announce_suite ontheflycheck

    if [ ! -f build/iimpcheck_parse -o ! -f build/iimpcheck_check -o ! -f build/iimpcheck_confirm ]; then
        error "ImpCheck executable(s) (iimpcheck_*) not present at ./build/ - cannot run this test."
    fi

    instancefile="instances/r3sat_200.cnf"
    test 1 -t=1 -mono=$instancefile -otfc=1 -otfci=1 -assertresult=VSAT $@
    test 1 -t=8 -mono=$instancefile -otfc=1 -otfci=1 -satsolver='ck+l+(c)*' -assertresult=VSAT $@
    test 4 -t=4 -mono=$instancefile -otfc=1 -otfci=1 -satsolver='ck+l+(c)*' -assertresult=VSAT $@
    
    for instancefile in instances/r3unsat_{2,3}00.cnf ; do
        test 1 -t=1 -mono=$instancefile -otfc=1 -otfci=1 -assertresult=VUNSAT $@
        test 1 -t=8 -mono=$instancefile -otfc=1 -otfci=1 -satsolver='ck+l+(c)*' -assertresult=VUNSAT $@
        test 4 -t=4 -mono=$instancefile -otfc=1 -otfci=1 -satsolver='ck+l+(c)*' -assertresult=VUNSAT $@
    done

    # Incremental jobs, with one file per revision
    for test in entertainment08 roverg10 ; do
        introduce_incremental_job $test
        test 2 -c=1 -t=2 -satsolver=CL -J=1 -incrementaltest -otfc=1 -otfci=1 $@
    done

    if [ ! -f build/impcake_parse -o ! -f build/impcake_check -o ! -f build/impcake_confirm -o ! -f build/gratchk ]; then
        error "ImpCake executable(s) (impcake_*) or GRATchk not present at ./build/ - cannot run this test."
    fi

    instancefile="instances/r3sat_200.cnf"
    test 1 -t=8 -mono=$instancefile -otfc=1 -otfci=0 -satsolver='ck+l+(c)*' -assertresult=VSAT $@
    test 4 -t=4 -mono=$instancefile -otfc=1 -otfci=0 -satsolver='ck+l+(c)*' -assertresult=VSAT $@
    instancefile="instances/r3unsat_200.cnf"
    test 1 -t=8 -mono=$instancefile -otfc=1 -otfci=0 -satsolver='ck+l+(c)*' -assertresult=VUNSAT $@
    test 4 -t=4 -mono=$instancefile -otfc=1 -otfci=0 -satsolver='ck+l+(c)*' -assertresult=VUNSAT $@
}

# Tests of the presets in config/presets/ that involve the SATWITHPRE application
# (orchestrated preprocessing and solving), and of the SATWITHPRE actor configurations.
function test_satwithpre() {
    announce_suite satwithpre

    # Presets running SATWITHPRE directly (sat-cascading-safe: incl. verification of the proof chain)
    for preset in sat-cascading-quick sat-cascading-safe fmcad26-sweepNsat-quick fmcad26-sweepNsat-exhaustive; do
        test_preset $preset 2 "^s SATISFIABLE" -t=2 -mono=instances/r3sat_300.cnf $@
        test_preset $preset 2 "^s UNSATISFIABLE" -t=2 -mono=instances/r3unsat_300.cnf $@
    done

    # Presets using SATWITHPRE for non-incremental SAT tasks of MaxSAT and SMT solving.
    # By default, such a task is only spawned after 5s (-nisd=5000); -nisd=1 makes sure
    # that SATWITHPRE is in fact used for these small instances.
    test_preset maxsat-with-pre 4 "^s OPTIMUM FOUND;^o 328$" -t=2 -nisd=1 \
        -mono=instances/wcnf/warehouses_wt-warehouse0.wcsp.wcnf $@
    for instance in rw_rule_candidate_vmcai_2022_bw512_3 modulus_true.c.17; do
        test_preset smt-with-pre 4 "^s UNSATISFIABLE" -t=2 -nisd=1 -mono=instances/smt/$instance.smt2 $@
    done

    # Each actor configuration of SATWITHPRE (MALLOBSWEEP actors require job communicators: -jcup)
    for config in config/satwithpre/actors_*.json; do
        for result in sat unsat; do
            mkdir -p $presetout
            testlabel="Actor configuration $config" assertlines="^s ${result^^}ISFIABLE" presetout_check=1 \
                test 2 -mono-app=SATWITHPRE \
                -preprocess-config=$config -jcup=0.05 -t=2 -s2f=$presetout/solution.txt \
                -mono=instances/r3${result}_300.cnf $@
        done
    done
}

# Tests of the further presets in config/presets/ (except for the fmcad26-sweep-exhaustive preset,
# which keeps sweeping for a long time by design).
function test_presets() {
    announce_suite presets

    # Real-time checking of results: also confirms the reported fingerprint (see check())
    test_preset sat-realtimecheck 2 "^s SATISFIABLE" -t=2 -mono=instances/r3sat_300.cnf -assertresult=VSAT $@
    test_preset sat-realtimecheck 2 "^s UNSATISFIABLE" -t=2 -mono=instances/r3unsat_300.cnf -assertresult=VUNSAT $@
    # Monolithic proof: the LRAT proof is checked afterwards (see check_preset_outputs())
    test_preset sat-monolithicproof 2 "^s SATISFIABLE" -t=2 -mono=instances/r3sat_300.cnf $@
    test_preset sat-monolithicproof 2 "^s UNSATISFIABLE" -t=2 -mono=instances/r3unsat_300.cnf $@
    # PalRUP: solving and checking in one run, and in two separate runs
    test_preset palrup-solve-check 2 "^s UNSATISFIABLE;PalRUP VALIDATED UNSAT" -t=2 -mono=instances/r3unsat_200.cnf $@
    keeppresetout=1 test_preset palrup-solve 2 "^s UNSATISFIABLE" -t=2 -mono=instances/r3unsat_200.cnf $@
    test_preset palrup-check 2 "^s UNSATISFIABLE;PalRUP VALIDATED UNSAT" -t=2 \
        -proof-dir=$(echo $presetout/proofs/proof*) -mono=instances/r3unsat_200.cnf $@
    # SMT solving
    for instance in rw_rule_candidate_vmcai_2022_bw512_3 modulus_true.c.17; do
        test_preset smtcomp26 2 "^s UNSATISFIABLE" -t=2 -mono=instances/smt/$instance.smt2 $@
    done
    # Sweeping alone does not decide the formula
    test_preset fmcad26-sweep-quick 2 "^s UNKNOWN" -t=2 -mono=instances/r3unsat_200.cnf $@
    # Incremental SAT solving (via the JSON API, see test_incremental())
    introduce_incremental_job entertainment08
    mkdir -p $presetout
    test 2 $(preset_options sat-incremental) -c=1 -t=2 -J=1 -incrementaltest -zero-only-logging=0 $@
}

if [ -z "$1" ] || [ "$1" == "-h" ] || [ "$1" == "--help" ]; then
    echo "Usage: [nocleanup=1] [testtimeout=<seconds per test, default 300>] [mpiimpl=<openmpi|mpich|...>] $0 [<mallob-option-overrides>] <test case> [<more test cases> ...]"
    echo "nocleanup=1 retains the log of each successful test as _systest.<n>; a failed test's artifacts are always retained."
    echo "Possible test cases: mono drysched sched osc stream inc manyinc incsched certunsat ontheflycheck oscontheflycheck presets satwithpre all"
    exit 0
fi

progopts=""
while [ ! -z "$1" ]; do
    arg="$1"
    case $arg in
        all)
            test_mono $progopts
            test_dry_scheduling $progopts
            test_scheduling $progopts
            test_oscillating $progopts
            test_job_streamer $progopts
            test_incremental $progopts
            test_many_incremental $progopts
            test_incremental_scheduling $progopts
            test_certified_unsat $progopts
            test_ontheflycheck $progopts
            test_oscillating_ontheflycheck $progopts
            test_presets $progopts
            test_satwithpre $progopts
            ;;
        mono)
            test_mono $progopts
            ;;
        drysched)
            test_dry_scheduling $progopts
            ;;
        sched)
            test_scheduling $progopts
            ;;
        osc)
            test_oscillating $progopts
            ;;
        oscontheflycheck)
            test_oscillating_ontheflycheck $progopts
            ;;
        stream)
            test_job_streamer $progopts
            ;;
        inc)
            test_incremental $progopts
            ;;
        manyinc)
            test_many_incremental $progopts
            ;;
        incsched)
            test_incremental_scheduling $progopts
            ;;
        certunsat)
            test_certified_unsat $progopts
            ;;
        ontheflycheck)
            test_ontheflycheck $progopts
            ;;
        presets)
            test_presets $progopts
            ;;
        satwithpre)
            test_satwithpre $progopts
            ;;
        -*)
            print_separator
            echo "Adding program option \"$arg\""
            progopts="$progopts $arg"
            ;;
        *)
            print_separator
            echo "Unknown argument $1"
            exit 1
    esac
    shift 1
done

print_separator
echo "All tests done."
