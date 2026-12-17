#!/bin/bash
#SBATCH --nodes=$DS_NODES
#SBATCH --ntasks-per-node=2
#SBATCH --cpus-per-task=48
#SBATCH --ntasks-per-core=2 # enables hyperthreading
#SBATCH -t $DS_RUNTIME_SLURMSTR
#SBATCH -p $DS_PARTITION # general or micro
#SBATCH --account=$DS_PROJECTNAME
#SBATCH -J $DS_JOBNAME
#SBATCH --ear=off # Needed for profiling / benchmarking
#SBATCH --switches=1 # Force a single island

# SBATCH --ear-mpi-dist=openmpi # For OpenMPI

# Variant of sbatch.sh which splits the $DS_NODES allocated nodes into groups
# of $DS_NODES_PER_RUN nodes each and runs one independent Mallob run per group
# concurrently. All groups pull instance IDs from the same .remaining_ids file.
# With DS_NODES_PER_RUN == DS_NODES, this behaves like sbatch.sh.

# SuperMUC has TWO processors with 24 physical cores each, totalling 48 physical cores (96 hwthreads)
# See: https://doku.lrz.de/download/attachments/43321076/SuperMUC-NG_computenode.png

module load slurm_setup; module unload devEnv/Intel/2019 intel-mpi; module load gcc/11 intel-mpi/2019-gcc cmake/3.14.5 gdb

username="$DS_USERNAME"
projname="$DS_PROJECTNAME"
starttime=$(date +%s)

# For debugging
hostname
module list
which mpirun
echo "#ranks: $SLURM_NTASKS"

build="build" # TODO your build directory for Mallob

# Environment variables
export PATH="$build/:$PATH"
export RDMAV_FORK_SAFE=1
export MALLOC_CONF="thp:always"

# HOME
globallogdir_base=logs/$DS_JOBNAME-$SLURM_JOB_ID
# WORK
if [ -d "$WORK_$DS_PROJECTNAME" ]; then globallogdir_base="$WORK_$DS_PROJECTNAME/$globallogdir_base"; fi
# SCRATCH
#if [ -d "$SCRATCH" ]; then globallogdir_base="$SCRATCH/$globallogdir_base"; fi

# Directories for writing and for storing logs
localtmpdir_base=${SCRATCH}/tmp/$DS_JOBNAME-$SLURM_JOB_ID # fast (?) disk
mkdir -p $localtmpdir_base $globallogdir_base

# Benchmark instances, one per line
benchmarkfile="/hppfs/work/$projname/$username/instances/2023+2024-unique.txt" # TODO benchmark file
if [ ! -f $benchmarkfile ]; then
    echo "Benchmark file not found!"
    exit 1
fi

# Failsafe: Exit if an unreasonable number of jobs of this kind have launched
echo "I" >> sbatch/generated/$DS_JOBNAME/.ticks
if [ $(cat sbatch/generated/$DS_JOBNAME/.ticks|wc -l) -gt $(($DS_LASTJOBIDX - $DS_FIRSTJOBIDX + 1)) ]; then exit; fi

lockfile=sbatch/generated/$DS_JOBNAME/.lock
idfile=sbatch/generated/$DS_JOBNAME/.remaining_ids

# Node groups: split the allocation into $numgroups disjoint groups of $nodes_per_run nodes
nodes_per_run=$DS_NODES_PER_RUN
nodes=($(scontrol show hostnames "$SLURM_JOB_NODELIST"))
if [ ${#nodes[@]} -ne $DS_NODES ]; then
    echo "ERROR: expected $DS_NODES nodes, but SLURM_JOB_NODELIST contains ${#nodes[@]}"
    exit 1
fi
if [ $(( $DS_NODES % $nodes_per_run )) -ne 0 ]; then
    echo "ERROR: DS_NODES=$DS_NODES is not divisible by DS_NODES_PER_RUN=$nodes_per_run"
    exit 1
fi
numgroups=$(( $DS_NODES / $nodes_per_run ))
ntasks_run=$(( $nodes_per_run * $SLURM_NTASKS_PER_NODE )) # MPI processes per Mallob run
echo "$numgroups groups of $nodes_per_run nodes, $ntasks_run ranks per run"

# One worker per node group. Runs in a background subshell, so all variables
# and exports (MALLOB_*) are local to the worker.
# Returns 0 if at least one instance was processed, 1 otherwise.
run_worker() {
    g=$1
    hosts=$(IFS=,; echo "${nodes[*]:$(( $g * $nodes_per_run )):$nodes_per_run}")
    echo "[g$g] hosts: $hosts"

    change=false # track if this worker makes any progress

    while [ $(( $(date +%s) - $starttime + $DS_SECONDSPERJOB + 30 )) -lt $DS_RUNTIME ]; do

        # obtain lock
        while ! mkdir $lockfile 2> /dev/null ; do
            if [ $(( $(date +%s) - $starttime + $DS_SECONDSPERJOB + 30 )) -gt $DS_RUNTIME ]; then
                break # timeout
            fi
            sleep 0.1
        done
        # lock held

        # exit if you may be unable to finish another job in time
        if [ $(( $(date +%s) - $starttime + $DS_SECONDSPERJOB + 30 )) -gt $DS_RUNTIME ]; then
            rmdir $lockfile # release lock
            break
        fi

        # extract next job from file of remaining instance IDs (should be constant-time)
        i=$(tail -n 1 $idfile)
        truncate -s -$((${#i} + 1)) $idfile # +1 for the newline

        rmdir $lockfile # release lock

        if [ -z "$i" ]; then
            # ID file is empty - all jobs should be done
            break
        fi

        change=true

        # Benchmark file
        f=$(cat $benchmarkfile|sed $i'q;d')

        localtmpdir="${localtmpdir_base}/tmp/$i" # make sure that proof and disk data are written on FAST, local disk
        globallogdir="${localtmpdir_base}/$i"
        outputlogdir="${globallogdir_base}"

        echo "[g$g] logdir: $globallogdir , localtmp: $localtmpdir , output: $outputlogdir"

        # TODO Configure Mallob
        timeout=$DS_SECONDSPERJOB
        cmd="$build/mallob -mono-app=SATWITHPRE -pb=1 -pef=1 -mono=$f -jwl=$timeout -T=$(($timeout+30)) -wam=60``000 -pre-cleanup=1 \
        -q=1 -log=$globallogdir -tmp=$localtmpdir -comment-outputlogdir=$outputlogdir -sro=${globallogdir}/processed-jobs.out -trace-dir=${globallogdir}/ -os=1 -v=4 -iff=0 -s2f=${globallogdir}/model -cm=0 \
        -rpa=1 -pph=${SLURM_NTASKS_PER_NODE} -mlpt=50``000``000 -t=$((${SLURM_CPUS_PER_TASK} / 2)) \
        -satsolver=[k_]w -isp=0 -div-phases=1 -div-noise=0 -div-seeds=1 -div-elim=0 -div-native=0 \
        -scll=60 -slbdl=60 -qcll=60 -qlbdl=60 -csm=3 -cfm=3 -cfci=30 -mscf=5 -bem=1 -aim=1 -rlbd=0 -ilbd=1 -randlbd=0 -scramble-lbds=0 \
        -seed=0 \
        -spd=${globallogdir}/ -spl=3"

        # Pre-create network-disk output directories to avoid many concurrent filesystem manips
        mkdir -p $(for rank in $(seq 0 $(($ntasks_run-1))); do echo $outputlogdir/$i/$rank; done)

        export MALLOB_GLOBALLOGDIR=$globallogdir
        export MALLOB_LOCALTMPDIR=$localtmpdir
        export MALLOB_OUTPUTLOGDIR=$outputlogdir
        export MALLOB_BUILDDIR=$build
        export MALLOB_NUMNODES=$nodes_per_run # epilog barrier waits for this many hosts

        # Assemble MPI command options: restrict this run to the group's hosts
        mpicall="mpiexec -n $ntasks_run -hosts $hosts -ppn $SLURM_NTASKS_PER_NODE --bind-to core --map-by numa -genvall"

        # Drop hint which file we're solving
        echo "[g$g] $f -> $globallogdir"

        # Launch
        echo "[g$g] $(date) JOB $i LAUNCHING"

        echo "[g$g] $mpicall $cmd"
        $mpicall bash -c "scripts/slurm/prolog.sh ; $cmd"

        sleep 3 # avoid "nodes are still busy" issue?
        $mpicall scripts/slurm/epilog.sh

        echo "[g$g] $(date) JOB $i FINISHED"

        sleep 3 # maybe a means to avoid "nodes are still busy" srun error?

    done # END OF WORKER LOOP

    if $change; then return 0; else return 1; fi
}

# Launch all workers concurrently (slightly staggered to avoid a burst of MPI launches)
pids=()
for g in $(seq 0 $(($numgroups-1))); do
    run_worker $g &
    pids+=($!)
    sleep 1
done

# Wait for all workers; the job made progress if any worker did
change=false
for pid in ${pids[@]}; do
    if wait $pid; then change=true; fi
done
echo "$(date) ALL WORKERS DONE"

# No progress made? => The chain is (about to be) done, so don't submit another task
if ! $change; then exit; fi

# Submit next instance, to begin after this job is done (do nothing if it fails)
sbatch --begin=now`#+$(($DS_RUNTIME+30))` sbatch/generated/$DS_JOBNAME/sbatch.sh
