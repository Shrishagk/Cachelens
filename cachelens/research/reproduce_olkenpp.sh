#!/bin/sh
# Runs the TTLs Matter authors' own OlkenPlusPlus class against a real-LRU reference.
# Needs: git, g++, python3, .NET 8 SDK. Their code is downloaded, not redistributed here.
# The only substitute is MinHeapStandIn.cs, replacing one third-party min-heap type.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
WORK=${1:-$(mktemp -d)}
mkdir -p "$WORK/harness"
git clone -q https://github.com/SariSultan/TTLsMatter-EuroSys24.git "$WORK/repo"
git -C "$WORK/repo" checkout -q f076b4e7574a3903bf0300dd83f21e76cce86e75
R="$WORK/repo/src/TTLsMatter"
cp "$HERE"/olkenpp/* "$WORK/harness/"
cp "$R/MRC/OlkenPlusPlus/OlkenPlusPlus.cs" "$R/MRC/Olken/OlkenAvl.cs" "$R/Datasets/Common/Entities/Request.cs" \
   "$R/Datasets/Common/Types/RequestType.cs" "$R/MRC/Tools/MrcConstructor.cs" \
   "$R/MRC/Common/IMrcGenerationAlgorithm.cs" "$WORK/harness/"
g++ -O2 -std=c++17 -o "$WORK/lru_gap" "$HERE/lru_gap.cpp"
cd "$WORK/harness"
dotnet build -c Release -o out harness.csproj >build.log 2>&1 || { cat build.log; exit 1; }

echo "== 4 requests: write A, write B, write C (expires at t=3), read A at t=5 =="
printf '0,1,4294967295,1\n1,2,4294967295,1\n2,3,3,1\n5,1,4294967295,1\n' > four.csv
echo "authors' code (cache size, miss ratio). Real LRU misses everything at size 2, i.e. ratio 1.0:"
dotnet out/harness.dll four.csv 10 1

echo "== stress workload, 50% short-TTL writes =="
"$WORK/lru_gap" --dump 0.5 churn50.csv > ours.txt
dotnet out/harness.dll churn50.csv 4000000 100 > theirs.csv
python3 -I "$HERE/compare.py" ours.txt theirs.csv
