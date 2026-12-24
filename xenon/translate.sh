#!/bin/bash
# translate.sh <folder with files/ and sys/>: translates the program of YOUR disc (PAL, revision 1) into C++, in
# generated_nsmbw/. What it makes holds the game's code: it stays on your PC, and .gitignore keeps it out of git.
set -eu
. "$(dirname "$0")/env.sh"
DISC="${1:?use: xenon/translate.sh <folder with files/ and sys/>}"
cd "$ROOT"
O=NSMBW-Decomp/original; mkdir -p $O
cp "$DISC/sys/main.dol" $O/wiimj2d.dol
RELS="d_basesNP d_en_bossNP d_enemiesNP d_profileNP"
python3 xenon/tools/unlz.py "$DISC/files/rels" $O $RELS
python3 xenon/tools/check_disc.py $O
export DOTNET_CLI_TELEMETRY_OPTOUT=1
dotnet build -c Release -p:WarningsNotAsErrors=NU1903 translator/src/Translator.Cli   # NU1903: a warning, not an error
CLI="dotnet run --no-build -c Release --project translator/src/Translator.Cli --"
P=projects/nsmbw; L=$(for r in $RELS; do printf "%s/nsmbw-%s.yml," $P $r; done); L=${L%,}
$CLI translate-recursive 0x80004050 --project $P/nsmbw.yml --outdir build/nsmbw/functions \
  --output-metadata build/nsmbw/base_translation_output.json --threads "$JOBS"
for r in $RELS; do
  $CLI translate-recursive 0x80004050 --project $P/nsmbw-$r.yml --outdir build/nsmbw-$r/functions \
    --output-metadata build/nsmbw-$r/base_translation_output.json --threads "$JOBS" --rel-projects $L
done
$CLI generate-nsmbw-data-init --project $P/nsmbw.yml --rel-projects $L
$CLI emit-nsmbw-build-shards --project $P/nsmbw.yml --modules-file $P/modules.txt --native-source-dir $P/native
rm -rf build/shards; cp -a generated_nsmbw/build_shards build/shards
python3 xenon/tools/abi_opt.py   # the 360's calling convention: registers instead of memory
python3 xenon/tools/hooks.py     # vibration
echo "Translation ready."
