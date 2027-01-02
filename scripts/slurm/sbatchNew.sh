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

# For Horeka2 we overwrite/add/remove some of these SBATCH values!

# SuperMUC has TWO processors with 24 physical cores each, totalling 48 physical cores (96 hwthreads)
# See: https://doku.lrz.de/download/attachments/43321076/SuperMUC-NG_computenode.png

# Variant of sbatch.sh which splits the $DS_NODES allocated nodes into groups
# of $DS_NODES_PER_RUN nodes each and runs one independent Mallob run per group
# concurrently. All groups pull instance IDs from the same .remaining_ids file.
# With DS_NODES_PER_RUN == DS_NODES, this behaves like sbatch.sh.
# Must be instantiated with generatejobchainNew.sh (global scripts).


# module unload devEnv/Intel/2019 intel-mpi; module load gcc/11 intel-mpi/2019-gcc cmake/3.14.5 gdb

# Slurm can "count" a job as started earlier than the actual node executing this script here,
# measure that delay to understand how severe this delay can be
script_start=$(date +%s)
echo "SLURM  start: $(date -d @${SLURM_JOB_START_TIME:-0})" # converts an integer into the date string
echo "SLURM  end:   $(date -d @${SLURM_JOB_END_TIME:-0})"
echo "SCRIPT start: $(date -d @$script_start)"
echo "SLURM_TO_SCRIPT_DELAY $(( script_start - ${SLURM_JOB_START_TIME:-$script_start} )) s"

source load_standard_modules.sh

username="$DS_USERNAME"
projname="$DS_PROJECTNAME"
starttime=$(date +%s)

onHoreka() {
  [[ $PROJECT == *toolbox* ]]
}


onOtus() {
  [[ $PC2SYSNAME =~ "Otus" ]] 
}

# For debugging
hostname
module list
which mpirun
echo "#ranks: $SLURM_NTASKS"
date

build="build" # TODO your build directory for Mallob

# Environment variables
export PATH="$build/:$PATH"
export RDMAV_FORK_SAFE=1
export MALLOC_CONF="thp:always"

# HOME
globallogdir_base=logs/$DS_JOBNAME-$SLURM_JOB_ID
# WORK
# if [ -d "$WORK_$DS_PROJECTNAME" ]; then globallogdir_base="$WORK_$DS_PROJECTNAME/$globallogdir_base"; fi
if onHoreka ; then
    if [[ -z $HOREKAWORK ]]; then
        echo "Error: \$HOREKAWORK is not set" >&2
        exit 1
    fi
    globallogdir_base="$HOREKAWORK/$globallogdir_base"
elif onOtus ; then 
    : "${PROJECT:?PROJECT is not set in sbatchNew}"
    globallogdir_base="$PC2PFS/$PROJECT/nicco/$globallogdir_base"
else
    # SuperMUC Work
    if [ -d "$WORK_$DS_PROJECTNAME" ]; then
      globallogdir_base="$WORK_$DS_PROJECTNAME/$globallogdir_base";
    fi
fi

# SCRATCH
#if [ -d "$SCRATCH" ]; then globallogdir_base="$SCRATCH/$globallogdir_base"; fi
if onOtus ; then
	SCRATCH="$PC2PFS/$PROJECT/nicco"
  # Otus has explicitly advertised node-local fast SSDs, reachable via /tmp
	TMPDIR="/tmp/nicco"
fi

echo "SCRATCH is: $SCRATCH"
echo "TMPDIR is:  $TMPDIR"
echo "$(hostname) rank ${OMPI_COMM_WORLD_RANK:-$PMI_RANK}: $(grep Cpus_allowed_list /proc/self/status)"

# Directories for writing and for storing logs
localtmpdir_base=${SCRATCH}/tmp/$DS_JOBNAME-$SLURM_JOB_ID # fast (?) disk
if onHoreka ; then
  # they advise to use $TMPDIR, though according to my logs above it also points to /scratch anyways...
  localtmpdir_base=${TMPDIR}/tmp/$DS_JOBNAME-$SLURM_JOB_ID #
fi

if onOtus ; then 
  localtmpdir_base=${TMPDIR}/tmp/$DS_JOBNAME-$SLURM_JOB_ID #
fi

mkdir -p $localtmpdir_base $globallogdir_base

# echo "numactl -H"
# numactl -H

# Benchmark instances, one per line
# benchmarkfile="/hppfs/work/$projname/$username/instances/2023+2024-unique.txt" # TODO benchmark file
benchmarkfile="$DS_BENCHMARKFILE"
if [ ! -f $benchmarkfile ]; then
    echo "Benchmark file not found!"
    exit 1
fi

# Failsafe: Exit if an unreasonable number of jobs of this kind have launched
echo "I" >> sbatch/generated/$DS_JOBNAME/.ticks
if [ $(cat sbatch/generated/$DS_JOBNAME/.ticks|wc -l) -gt $(($DS_LASTJOBIDX - $DS_FIRSTJOBIDX + 1)) ]; then exit; fi

lockfile=sbatch/generated/$DS_JOBNAME/.lock
idfile=sbatch/generated/$DS_JOBNAME/.remaining_ids

# Slurms own variable is more accurate than our manual calculation, which is only used as a fallback
slurm_job_end=${SLURM_JOB_END_TIME:-$(( starttime + $DS_RUNTIME ))}
slurm_time_left() { echo $(( slurm_job_end - $(date +%s) )); }

# Buffer times for within Mallob (startup, teardown, ...) and for operations within this sbatch (prolog, epilog, ...)
SLURM_OVERHEAD_BUFFER=40
MALLOB_OVERHEAD_BUFFER=20

is_enough_time_remaining() {
  (( $(slurm_time_left) >  $DS_SECONDSPERJOB + SLURM_OVERHEAD_BUFFER))
}

# Node groups: split the allocation into $numgroups disjoint groups of $nodes_per_run nodes each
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

# One worker per node group, executing the former main loop on its own nodes only.
# Runs in a background subshell, so all variables and exports (MALLOB_*) are local to the worker.
# Returns 0 if at least one instance was processed, 1 otherwise.
run_worker() {
    g=$1
    group_nodes=("${nodes[@]:$(( $g * $nodes_per_run )):$nodes_per_run}")
    hosts=$(IFS=,; echo "${group_nodes[*]}")                                                     # Intel MPI: h1,h2
    ompi_hosts=$(for h in "${group_nodes[@]}"; do echo -n "$h:$SLURM_NTASKS_PER_NODE,"; done)  # Open MPI: h1:2,h2:2
    ompi_hosts=${ompi_hosts%,}
    echo "hosts: $hosts"

    change=false # track if this worker makes any progress

    while is_enough_time_remaining; do

        # obtain lock
        got_lock=false
        while is_enough_time_remaining; do
            if mkdir $lockfile 2>/dev/null; then got_lock=true; break; fi
            sleep 0.1
        done
        if ! $got_lock; then
          # lock is not ours -> NOT removing it
          # and we also ran out of time, so breaking out of the overall loop
          break;
        fi
        # lock held

        # extract next job from file of remaining instance IDs (should be constant-time)
        i=$(tail -n 1 $idfile)
        truncate -s -$((${#i} + 1)) $idfile # +1 for the newline

        rmdir $lockfile # release lock

        if [ -z "$i" ]; then
            # ID file is empty - all jobs should be done
            break
        fi

        change=true

        echo ""
        echo ""
        echo ""
        echo "try index: $i"

        # Benchmark file
        f=$(cat $benchmarkfile|sed $i'q;d')

        localtmpdir="${localtmpdir_base}/tmp/$i" # make sure that proof and disk data are written on FAST, local disk
        globallogdir="${localtmpdir_base}/$i"
        outputlogdir="${globallogdir_base}"

        # Filesystem can take a long time to provide a simple file - warm it up, such that solver doesn't eat that delay
        if [[ -z "$DS_NOBUFFERCOPY" ]]; then
          # default path, as usually DS_NOBUFFERCOPY is not set
          buffered_dir="$SCRATCH/buffercopy/$SLURM_JOB_ID/$i"   # unique per job and instance to avoid clashes
          t_start=$(date +%s.%N)
          echo "BUFFERCOPY_START $(date +"%T.%3N")"
          mkdir -p "$buffered_dir"
          # if ! cat "$f" > /dev/null; then
            # echo "ERROR: buffer copy/read failed" >&2
          # fi
          #
          # we want to remember the full original source path, so we copy the whole path
          if cp --parents "$f" "$buffered_dir" && [[ -s "${buffered_dir%/}/${f#/}" ]]; then
              f="${buffered_dir%/}/${f#/}" # set to new buffer path and remove double slashes
            else
              echo "ERROR: buffer copy failed, using original path $f" >&2
          fi
          echo "BUFFERCOPY_END   $(date +"%T.%3N")"
          t_end=$(date +%s.%N)
          awk -v s="$t_start" -v e="$t_end" 'BEGIN { printf "BUFFERCOPY_DUR   %.3f s\n", e - s }'
          echo "BUFFERED_INSTANCE_PATH $f"
        fi

        # Pre-create network-disk output directories to avoid many concurrent filesystem manips
        mkdir -p $(for rank in $(seq 0 $(($ntasks_run-1))); do echo $outputlogdir/$i/$rank; done)

        # After these filesystem interactions (which can be blocking for >1 minute) we might no longer have enough time for solving, abort in that case and requeue the instance
        if ! is_enough_time_remaining; then
            echo "$(date) JOB $i SKIPPED after copy: only $(slurm_time_left) s left -> returning ID to queue"
            [[ -z "$DS_NOBUFFERCOPY" ]] && rm -rf "$buffered_dir"
            while ! mkdir $lockfile 2>/dev/null; do
              sleep 0.1;
            done
            echo "$i" >> $idfile
            rmdir $lockfile
            break
        fi

        # Only now we comitted to this instance
        echo "logdir: $globallogdir , localtmp: $localtmpdir , output: $outputlogdir"
        echo "jobname:  $DS_JOBNAME"
        echo "index:    $i"
        echo "group:    $g"
        echo "hosts:    $hosts"
        echo "logdir:   $globallogdir"
        echo "localtmp: $localtmpdir"
        echo "output:   $outputlogdir"
        echo "instance: $f"
        echo "SLURM_NTASKS_PER_NODE" $SLURM_NTASKS_PER_NODE
        echo "SLURM_CPUS_PER_TASK: " $SLURM_CPUS_PER_TASK

        # TODO Configure Mallob
        ##-sat-config-files=config/sat/kissat-searchsatunsat.json
        #
        timeout=$DS_SECONDSPERJOB
        preset="$(config/presets/supermuc/satwithpre | tr '\n' ' ')"
        cmd="$build/mallob $preset \
        -mono=$f -jwl=$timeout -T=$(($timeout+$MALLOB_OVERHEAD_BUFFER)) \
        -pph=${SLURM_NTASKS_PER_NODE} -t=$((${SLURM_CPUS_PER_TASK} / $SLURM_NTASKS_PER_CORE)) \
        -log=$globallogdir -tmp=$localtmpdir -comment-outputlogdir=$outputlogdir \
        -sro=${globallogdir}/processed-jobs.out \
        -trace-dir=${globallogdir}/ \
        -psds=1 \
        -preprocess-config=$DS_ACTORFILE
        "

        # DIVISION BY 2 (SLURM_NTASKS_PER_CORE) per default in the solvercount flag -t=... because the slurm variable counts hwthreads since we activated hyperthreading,
        # but we want to spawn only spawn a SAT-Solver for every physical core, which is half of the number of hwthreads that each process receives


        export MALLOB_GLOBALLOGDIR=$globallogdir
        export MALLOB_LOCALTMPDIR=$localtmpdir
        export MALLOB_OUTPUTLOGDIR=$outputlogdir
        export MALLOB_BUILDDIR=$build
        export MALLOB_NUMNODES=$nodes_per_run # the epilog barrier waits for this many hosts

        # For SuperMuc, Intel MPI bindings need to be provided via these exports.
        # Pinning each rank to one socket, 24 cores + their 24 hyperthreads (48 logical CPUs)
        # compact for a nice order
        export I_MPI_PIN=1
        export I_MPI_PIN_DOMAIN=socket
        export I_MPI_PIN_ORDER=compact

        # Assemble MPI command options, restricted to this group's hosts
        if onHoreka ; then
          # HoreKa: Open MPI; PE for each process counts physical cores
          mpicall="mpirun -n $ntasks_run --host $ompi_hosts --bind-to core --map-by numa:PE=$((SLURM_CPUS_PER_TASK / 2)) --report-bindings \
            -x PATH -x RDMAV_FORK_SAFE -x MALLOC_CONF -x MALLOB_GLOBALLOGDIR -x MALLOB_LOCALTMPDIR \
            -x MALLOB_OUTPUTLOGDIR -x MALLOB_BUILDDIR -x MALLOB_NUMNODES"
        elif onOtus ; then
	# srun is preferred over mpirun, according to the Otus documentation 
	mpicall="srun --mpi=pmix -N $nodes_per_run -n $ntasks_run -w $hosts \
	    --ntasks-per-node=$SLURM_NTASKS_PER_NODE --cpus-per-task=$SLURM_CPUS_PER_TASK \
	    --cpu-bind=cores --distribution=block:block"
	else
          # SuperMUC: Intel MPI. Factored out the pinning into I_MPI_* variables above
          mpicall="mpiexec -n $ntasks_run -hosts $hosts -ppn $SLURM_NTASKS_PER_NODE -genvall"
        fi

        # Drop hint which file we're solving
        echo "$f -> $globallogdir"

        # Launch
        echo "$(date) JOB $i LAUNCHING"

        echo $mpicall $cmd
        $mpicall bash -c "scripts/slurm/prolog.sh ; $cmd"

        echo "$(date) JOB $i FINISHED"
        sleep 3 # avoid "nodes are still busy" issue?
        echo "$(date) EPILOG"
        epilog_start=$(date +%s.%N)

	# srun/mpirun epilog only returns once all nodes are done. 
	# we need the .alldone later in postrun.sh
	if $mpicall scripts/slurm/epilog3.sh && [ ! -e "$outputlogdir/$i/.movefailed" ]; then
	    touch "$outputlogdir/$i/.alldone"
	fi

        # Clean up the buffered instance
        [[ -z "$DS_NOBUFFERCOPY" ]] && [[ -n "$buffered_dir" ]] && rm -rf "$buffered_dir"


        echo "$(date) EPILOG END"
        epilog_end=$(date +%s.%N)
        awk -v s="$epilog_start" -v e="$epilog_end" 'BEGIN { printf "EPILOG_DUR   %.3f s\n", e - s }'

        sleep 3 # maybe a means to avoid "nodes are still busy" srun error?

    done # END OF WORKER LOOP

    if $change; then return 0; else return 1; fi
}

# Launch all workers concurrently, each one's output prefixed with its group index.
# Slightly staggered to avoid a burst of simultaneous MPI launches.
pids=()
for g in $(seq 0 $(($numgroups-1))); do
    # { run_worker $g 2>&1 | sed -u "s/^/[g$g] /" ; exit ${PIPESTATUS[0]} ; } &
    # there are some irrelevant html parser errors which we dont want to see when we grep for "error"
    { run_worker $g 2>&1 | sed -u -e '/http_parser/d' -e "s/^/[g$g] /" ; exit ${PIPESTATUS[0]} ; } &
    pids+=($!)
    sleep 1
done

# Wait for all workers; this job made progress if any worker did
change=false
for pid in ${pids[@]}; do
    if wait $pid; then change=true; fi
done
echo "$(date) ALL WORKERS DONE"

# No progress made? => The chain is (about to be) done, so don't submit another task
if ! $change; then exit; fi

# Submit next instance, to begin after this job is done (do nothing if it fails)
sbatch --begin=now`#+$(($DS_RUNTIME+$SLURM_OVERHEAD_BUFFER))` sbatch/generated/$DS_JOBNAME/sbatch.sh
