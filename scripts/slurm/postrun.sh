#!/bin/bash

source scripts/slurm/account.sh # $projectname , $username
source $ACCOUNTINFO

# set -e

onHoreka() {
  [[ $PROJECT == *toolbox* ]]
}


onOtus() {
  [[ $PC2SYSNAME =~ "Otus" ]] 
}

jobname="$1"
outdir="/hppfs/work/$projectname/$username/logs/${jobname}"
if onHoreka ; then
    # HoreKa
    if [[ -z $HOREKAWORK ]]; then
        echo "Error: \$HOREKAWORK is not set" >&2
        exit 1
    fi
    outdir="$HOREKAWORK/logs/${jobname}"
fi

if onOtus ; then
    outdir="$PC2PFS/$PROJECT/nicco/logs/${jobname}"
    # NOT copying to $PC2PFS, because it has a 500.000 file limit
    # Instead to $PC2DATA which  does not have such a limit
    # But we had to use $PC2PFS, because $PC2DATA can be written to only be the login-node, not the compute-nodes
    # outdir="$PC2DATA/$PROJECT/nicco/logs/${jobname}"
fi


openids=$(cat sbatch/generated/${jobname}/.remaining_ids)
if ! [ -z "$openids" ]; then
    echo "ERROR: Remaining open job IDs: $openids"
    echo "If you are fine with this, execute \"> sbatch/generated/${jobname}/.remaining_ids\" and retry."
    exit 1
fi

mkdir -p "$outdir/"
for f in $outdir-*/*/.alldone ; do
    if [ -d "$outdir/$(basename $(dirname $f))" ]; then continue; fi
    mv $(dirname $f) "$outdir/"
done
mv sbatch/generated/${jobname}/sbatch.sh "$outdir/"
mv sbatch/generated/${jobname}/config/ "$outdir/"
echo $outdir-*/ | grep -oE "\-[0-9]{7}/" | grep -oE "[0-9]{7}" | while read slurmid; do
    if ! [ -f slurm-${slurmid}.out ]; then
       echo "WARN: Slurm file slurm-${slurmid}.out not present"
       continue
    fi
    mv slurm-${slurmid}.out "$outdir/"
done

for globallogdir in $outdir/*/ ; do
    if [ $(basename $globallogdir) = "config" ]; then
            continue
    fi
    grep -m 1 "Program options" "$globallogdir/0/log.0" | grep -oP "mono=.*? " | sed 's/mono=//g' | awk '{print $1}' > "$globallogdir/instance.txt"
done

echo "All logs and sbatch / SLURM files moved to: $outdir"
echo ""

rm sbatch/generated/${jobname}/.ticks # tick list for job counting failsafe
rm sbatch/generated/${jobname}/.remaining_ids
rmdir sbatch/generated/${jobname}

echo ""
echo "If all went well, you can now delete the old log directories by executing:"
echo "    rm -rf $outdir-*"

PERMANENT=$PC2DATA/$PROJECT/nicco/logs
mkdir -p $PERMANENT
mv $outdir $PERMANENT

