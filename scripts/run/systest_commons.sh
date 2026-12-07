#!/bin/bash

# Maximum duration of a single test (in seconds). When it is exceeded, the test's entire
# process group (mpirun, Mallob, SAT subprocesses, proof checkers) is terminated.
if [ -z "$testtimeout" ]; then testtimeout=300; fi

# Runs a command with the above time limit. "timeout" puts itself and the command into a new
# process group. Once the command has ended (normally, by a crash, or by the time limit),
# any processes left in this group (e.g., SAT subprocesses of a crashed Mallob process) are killed.
function run_with_limit() {
    timeout -k 10 $testtimeout "$@" &
    local pid=$!
    wait $pid
    local rc=$?
    kill -KILL -- -$pid 2>/dev/null
    return $rc
}

# Directory for the files written by tests of presets (solutions, proofs, logs).
# Keep this path short: the PalRUP checker currently crashes for very long paths.
presetout=_systest_presets

function cleanup() {
    set +e
    # Outputs of a preset test can be kept for the next test (e.g., a proof to be checked)
    if [ -z "$keeppresetout" ]; then rm -rf $presetout 2>/dev/null; fi
    rm .api/jobs.0/*/*.json _systest .job-desc-template .client-template _incremental_jobs-* /dev/shm/edu.kit.iti.mallob* 2> /dev/null
    rm .*.pipe .timing.* _mallob_exitcode _systest_witness 2>/dev/null
    rm -rf ./certunsattest-*/ 2>/dev/null
    set -e
}

function error() {
    echo "ERROR: $@"
    exit 1
}

function print_separator() {
    echo "--------------------------------------------------------------------------------"
}

# Fails the test if a test's command did not exit successfully.
function check_exit_code() {
    if [ "$1" == 124 ] || [ "$1" == 137 ]; then
        error "Test was terminated (time limit of ${testtimeout}s exceeded)."
    elif [ "$1" != 0 ]; then
        error "Test command exited with code $1."
    fi
}

# Submits the revisions of an incremental job one by one and checks their results.
# Expects $mallobpid (the subshell running Mallob) and the file _mallob_exitcode,
# which appears as soon as Mallob has exited.
function run_incremental() {
    function fail() {
        echo "ERROR: $@"
        # Terminate Mallob: signals the "timeout" process (child of the subshell running Mallob),
        # which then terminates its entire process group
        pkill -TERM -P $mallobpid 2>/dev/null
        exit 1
    }
    echo "$BASHPID: Reading incremental job from $1"
    while read line; do

        file=$(echo $line|awk '{print $1}')
        result=$(echo $line|awk '{print $2}')

        echo "$BASHPID: Initiate $file"
        cp .api/jobs.0/{introduced,in}/$file

        if [ "$result" == "" ] ; then
            continue
        fi

        donefile=.api/jobs.0/out/admin.$file
        while [ ! -f $donefile ]; do
            if [ -f _mallob_exitcode ] && [ ! -f $donefile ]; then
                fail "Mallob exited without reporting a result for $file."
            fi
            sleep 0.1
        done
        sleep 0.1 # let the result file be written completely

        echo "$BASHPID: Found $donefile"

        if [ $result == unsat ] ; then
            if ! grep -q '"resultstring": "UNSAT"' $donefile ; then
                fail "Expected result UNSAT for $file was not found."
            fi
        elif [ $result == sat ] ; then
            if ! grep -q '"resultstring": "SAT"' $donefile ; then
                fail "Expected result SAT for $file was not found."
            fi
        fi
        rm $donefile
    done < $1
    echo "$BASHPID: Done."
}

function run() {
    echo "[$testcount] -np $@"
    np=$1
    shift 1
    echo "ARGS: $@" > _systest
    set +e
    if echo "$@"|grep -q "incrementaltest"; then
        rm -f _mallob_exitcode
        (
            RDMAV_FORK_SAFE=1 PATH=build/:$PATH run_with_limit mpirun -np $np $MPIOPTS build/mallob $@ >> _systest 2>&1
            echo $? > _mallob_exitcode
        ) &
        mallobpid=$!
        incpids=""
        for f in _incremental_jobs-* ; do
            run_incremental "$f" &
            incpids="$incpids $!"
        done
        incfailed=false
        for pid in $incpids; do
            if ! wait $pid; then incfailed=true; fi
        done
        wait $mallobpid
        rc=$(cat _mallob_exitcode)
        set -e
        if $incfailed; then
            error "Incremental job(s) failed (see above)."
        fi
    else
        RDMAV_FORK_SAFE=1 PATH=build/:$PATH run_with_limit mpirun -np $np $MPIOPTS build/mallob $@ >> _systest 2>&1
        rc=$?
        set -e
    fi
    check_exit_code $rc
}

function run_cert_unsat() {
    echo "[$testcount] certunsat -np $@"
    np=$1
    shift 1
    echo "ARGS: $@" > _systest
    set +e
    # The proof is written to a directory removed by cleanup(), not to ./proof.lrat
    run_with_limit bash scripts/run/run_certify_unsat.sh --no-cleanup --np $np --proof certunsattest-proof/proof.lrat $@ >> _systest 2>&1
    rc=$?
    set -e
    check_exit_code $rc
    if grep -q "assertresult=UNSAT" _systest; then
        if ! grep -q "^MALLOB_RESULT 20" _systest || ! grep -qE "^(c|s) VERIFIED" _systest; then
            error "UNSAT was not reported and verified successfully!"
        fi
    elif grep -q "assertresult=SAT" _systest; then
        if ! grep -q "^MALLOB_RESULT 10" _systest; then
            error "SAT was not reported!"
        fi
    fi
}

function check() {
    if grep -q ERROR _systest ; then
        error "An error occurred during the execution."
    fi
    if [ ! -z "$assertlines" ]; then
        # Each of the ";"-separated (extended) regular expressions must match a line
        # in the output or in a solution file written by the test
        IFS=';' read -ra regexes <<< "$assertlines"
        for regex in "${regexes[@]}"; do
            if ! cat _systest $presetout/solution.txt* 2>/dev/null | grep -qE "$regex" ; then
                error "Expected output \"$regex\" was not found."
            fi
        done
    fi
    if [ ! -z "$presetout_check" ]; then
        check_preset_outputs
    fi
    if grep -q "assertresult=SAT" _systest && ! grep -q "found result SAT" _systest ; then
        error "Expected result SAT was not found."
    fi
    if grep -q "assertresult=UNSAT" _systest && ! grep -q "found result UNSAT" _systest ; then
        error "Expected result UNSAT was not found."
    fi
    if grep -qE "assertresult=VSAT" _systest && grep -q -- "-otfci=0" _systest; then
        # On-the-fly checking with ImpCake: models are verified by GRATchk at the client
        if ! grep -q "^s SATISFIABLE" _systest; then
            error "Expected result SATISFIABLE was not found."
        fi
        if ! grep -qE "GRATCHK #[0-9]+ VERIFIED SAT" _systest; then
            error "SATISFIABLE was not verified by GRATchk."
        fi
    elif grep -qE "assertresult=VUNSAT" _systest && grep -q -- "-otfci=0" _systest; then
        # On-the-fly checking with ImpCake: confirm the reported fingerprint with ImpCake's confirmer
        if ! grep -q "^s UNSATISFIABLE" _systest; then
            error "Expected result UNSATISFIABLE was not found."
        fi
        sig=$(grep -oE "IMPCHK_CONFIRM [0-9]+ 20 [0-9a-f]{32}" _systest|head -1|awk '{print $4}')
        keyseed=$(grep -oE "\-key-seed=[0-9]+" _systest|head -1)
        if [ -z "$sig" ] || [ -z "$keyseed" ]; then
            error "No fingerprint (IMPCHK_CONFIRM) reported for result 20."
        fi
        input=$(head -1 _systest|grep -oE "\-mono=[^ ]+"|sed 's/-mono=//')
        build/impcake_confirm $keyseed -formula=$input -result=20 -sig=$sig >> _systest 2>&1
        if ! grep -q "^s VERIFIED UNSATISFIABLE" _systest; then
            error "UNSATISFIABLE was not properly verified."
        fi
    elif grep -qE "assertresult=V(UN)?SAT" _systest; then
        # On-the-fly checking: confirm the checker's fingerprint of the result with ImpCheck's
        # confirmer, using a witness file built from the reported IMPCHK_CONFIRM line
        if grep -q "assertresult=VSAT" _systest; then res=10; resstr=SATISFIABLE; else res=20; resstr=UNSATISFIABLE; fi
        if ! grep -q "^s $resstr" _systest; then
            error "Expected result $resstr was not found."
        fi
        confirmline=$(grep -oE "IMPCHK_CONFIRM [0-9]+ $res [0-9a-f]{32}" _systest|head -1)
        keyseed=$(grep -oE "\-key-seed=[0-9]+" _systest|head -1)
        if [ -z "$confirmline" ] || [ -z "$keyseed" ]; then
            error "No fingerprint (IMPCHK_CONFIRM) reported for result $res."
        fi
        echo "$confirmline"|awk '{print $2,$3,$4}' > _systest_witness
        input=$(head -1 _systest|grep -oE "\-mono=[^ ]+"|sed 's/-mono=//')
        build/iimpcheck_confirm $keyseed -formula=$input -witness=_systest_witness >> _systest 2>&1
        if ! grep -q "^s VERIFIED $resstr" _systest; then
            error "$resstr was not properly verified."
        fi
    fi
    if grep -q "checkjsonresults" _systest; then
        cd .api/jobs.0/introduced
        for f in *.json; do
            if [ ! -f ../out/$f ]; then
                error "No result JSON reported for $f."
            fi
            if echo $f|grep -qi unsat ; then
                if ! grep -q '"resultstring": "UNSAT"' ../out/$f ; then
                    error "Expected result UNSAT for $f was not found."
                fi
            elif echo $f|grep -qi sat ; then
                if ! grep -q '"resultstring": "SAT"' ../out/$f ; then
                    error "Expected result SAT for $f was not found."
                fi
            fi
        done
        cd ../../..
    fi
    if [ '/dev/shm/edu.kit.iti.mallob*' != "$(echo /dev/shm/edu.kit.iti.mallob*)" ]; then
        error "Shared memory segment(s) not cleaned up: $(echo /dev/shm/edu.kit.iti.mallob*)"
    fi
    # Report sysstate
    grep -oE "sysstate busyratio=[0-9\.]+" _systest|grep -oE "[0-9\.]+" \
    |awk 'BEGIN {nsubopt=0; nconssubopt=0; maxcons=0} $1 < 1 {nsubopt+=1; nconssubopt+=1} $1 >= 1 {maxcons=maxcons<nconssubopt?nconssubopt:maxcons; nconssubopt=0} {sum+=$1} END {printf("%i/%i subopt. loads (max. %i consecutively), avg. load %.3f; ", nsubopt, NR, maxcons, sum==0?1:sum/NR)}'
    # Report solved jobs
    grep -oE "(TIMEOUT|SOLUTION) #" _systest|awk '$1 == "TIMEOUT" {timeouts+=1} $1 == "SOLUTION" {solved+=1} END {printf("%i solved, %i timeouts; ", solved, timeouts)}'
    # Report successful sharings
    grep -oE ":0 CS last sharing:" _systest|awk 'END {printf("%i sharing operations; ", NR)}'
    # Report over-due sharing epochs
    grep -oE "Next epoch over-due -- [0-9]+ periods skipped" _systest|awk '{max=max>$5?max:$5} END {printf("%i epoch delays (max: by %i epochs)\n", NR, max)}'
}

# After a successful test: retain the test's log as _systest.<testcount> (if nocleanup is set)
# and remove all other artifacts, which would interfere with subsequent tests.
# (After a failed test, the script exits without cleaning up.)
function finish_test() {
    if [ ! -z $nocleanup ]; then cp _systest _systest.$testcount; fi
    testcount=$((testcount+1))
    cleanup
}

function test() {
    print_separator
    if [ ! -z "$testlabel" ]; then echo "$testlabel"; fi
    run $@
    check $@
    finish_test
}

function test_cert_unsat() {
    print_separator
    run_cert_unsat $@
    check $@
    finish_test
}

# Checks that the model ("v" lines) in solution file $2 satisfies the clauses of CNF file $1.
function check_model() {
    if ! grep -q "^v " $2 ; then error "No model found in $2."; fi
    awk 'FNR==NR {if ($1 == "v") for (i = 2; i <= NF; i++) val[$i] = 1; next}
        /^[cp%]/ || NF == 0 {next}
        {for (i = 1; i <= NF; i++) {
            if ($i == 0) {nbClauses++; if (!sat) nbFalsified++; sat = 0}
            else if ($i in val) sat = 1
        }}
        END {if (nbClauses == 0 || nbFalsified > 0) exit 1}' $2 $1 \
    || error "The model in $2 does not satisfy $1."
}

# Verifies what a preset test has written to $presetout/: models of satisfiable CNF formulas,
# and proofs of unsatisfiability (a monolithic LRAT proof or a chain of preprocessing proofs).
function check_preset_outputs() {
    input=$(head -1 _systest|grep -oE "\-mono=[^ ]+"|sed 's/-mono=//')
    if ! echo "$input"|grep -q "\.cnf$"; then return; fi
    if grep -q "^s SATISFIABLE" $presetout/solution.txt 2>/dev/null; then
        check_model $input $presetout/solution.txt
    fi
    if grep -q "^s UNSATISFIABLE" _systest; then
        if [ -f $presetout/proof.lrat ]; then
            build/standalone_lrat_checker $input $presetout/proof.lrat >> _systest 2>&1
            if ! grep -q "^s VERIFIED" _systest; then error "LRAT proof was not verified."; fi
        fi
        for proofdir in $presetout/proof/*/; do
            if [ ! -d "$proofdir" ]; then continue; fi
            if ! build/chaincheck $input $proofdir >> _systest 2>&1 || ! grep -q "All steps verified" _systest; then
                error "Proof chain in $proofdir was not verified."
            fi
        done
    fi
}

# Prints the options of a preset in config/presets/, with all of its output paths
# redirected to $presetout/ (so that no files in the working directory are overwritten).
function preset_options() {
    bash config/presets/$1 | tr '\n' ' ' \
    | sed -E "s#(^| )-(s2f|smt-out-file|proof-dir|proof|log|palrup-check-dir)=#\1-\2=$presetout/#g"
}

# Runs a test with the options of a preset in config/presets/, in a similar way as
# scripts/run/mallob_local.sh does: with at least as many processes as the preset demands
# (-minprocs) and with -rpa=1 -pph=<#processes>. All logging is enabled (-zero-only-logging=0)
# so that errors at any process are noticed. Afterwards, models and proofs are verified.
# Usage: test_preset <preset> <#processes> <expected output: regexes separated by ";"> <options>
function test_preset() {
    local preset=$1 np=$2 expected=$3
    shift 3
    local opts=$(preset_options $preset)
    if echo "$opts"|grep -qE "^ *-minprocs "; then
        local minprocs=$(echo $opts|awk '{print $2}')
        opts=$(echo $opts|cut -d' ' -f3-)
        if [ $np -lt $minprocs ]; then np=$minprocs; fi
    fi
    mkdir -p $presetout
    testlabel="Preset $preset" assertlines="$expected" presetout_check=1 test $np $opts -rpa=1 -pph=$np -zero-only-logging=0 $@
}

function introduce_job() {
    jobname=$1
    instance=$2
    if [ -z $wclimit ]; then wclimit="0"; fi
    if [ -z $arrival ]; then arrival="0"; fi
    if [ -z $dependency ]; then dependency=""; fi
    if [ -z $application ]; then application="SAT"; fi
    if [ -z $maxdemand ]; then maxdemand="0"; fi
    if [ -z $priority ]; then priority="1"; fi
    if [ -z "$appconfig" ]; then appconfig="{}"; fi
    echo '{ "application": "'$application'", "arrival": '$arrival', "dependencies": ['$dependency'], "user": "admin", "name": "'$jobname'", "files": ["'$instance'"], "priority": '$priority', "wallclock-limit": "'$wclimit'", "cpu-limit": "0", "max-demand": '$maxdemand', "configuration": '"$appconfig"' }' > .api/jobs.0/in/$1.json
    cp .api/jobs.0/in/$1.json .api/jobs.0/introduced/admin.$1.json
}

globalcount=1
function introduce_incremental_job() {
    jobname=${globalcount}-$1
    instance=instances/incremental/$1
    r=0
    last_revname=""
    while read -r result; do
        revname=${jobname}-${r}-$result
        cnfname=${instance}-${r}.cnf
        if [ $r == 0 ] ; then
            echo '{"cpu-limit": "0", "files": ["'$cnfname'"], "incremental": true, "application": "SAT",
            "name": "'$revname'", "priority": 1.0, "user": "admin",
            "wallclock-limit": "0"}' > .api/jobs.0/introduced/${revname}.json
        else
            echo '{"cpu-limit": "0", "files": ["'$cnfname'"], "incremental": true, "application": "SAT",
            "name": "'$revname'", "precursor": "admin.'$last_revname'", "priority": 1.0, "user": "admin",
            "wallclock-limit": "0"}' > .api/jobs.0/introduced/${revname}.json
        fi
        r=$((r+1))
        last_revname=$revname
        echo ${revname}.json $result >> _incremental_jobs-$globalcount
    done < instances/incremental/$1

    revname=${jobname}-${r}-$result
    echo '{"cpu-limit": "0", "files": ["NONE"], "incremental": true, "done": true, "application": "SAT",
        "name": "'$revname'", "precursor": "admin.'$last_revname'", "priority": 1.0, "user": "admin",
        "wallclock-limit": "0"}' > .api/jobs.0/introduced/${revname}.json
    echo ${revname}.json >> _incremental_jobs-$globalcount

    globalcount=$((globalcount+1))
}

export -f cleanup
export -f error
export -f print_separator
export -f check_exit_code
export -f run_with_limit
export -f run_incremental
export -f run
export -f run_cert_unsat
export -f check
export -f finish_test
export -f test
export -f test_cert_unsat
export -f check_model
export -f check_preset_outputs
export -f preset_options
export -f test_preset
export -f introduce_job
export -f introduce_incremental_job
