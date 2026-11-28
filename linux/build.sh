#!/usr/bin/env bash
# Linux counterpart of Installer/BuildWorldCup2010.ps1 (source build, Vulkan).
#
# Recompiles the game from your own extracted ISO: nothing from the game is
# shipped in this repository.
#
#   linux/build.sh --game-data <extracted ISO> --output <install dir> \
#                  [--workspace <dir>] [--jobs N]
#
# REXSDK_DIR points at the ReXGlue source tree (pinned commit, with
# patches/rexglue-v0.3-local.patch applied); it defaults to ./ReXGlue.
set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
template="$repo_root/Installer/recomp-template"
preset="linux-amd64-release"

game_data="" output="" workspace="$repo_root/build-linux" jobs=2
while [ $# -gt 0 ]; do
    case "$1" in
        --game-data) game_data="$2"; shift 2 ;;
        --output)    output="$2"; shift 2 ;;
        --workspace) workspace="$2"; shift 2 ;;
        --jobs)      jobs="$2"; shift 2 ;;
        -h|--help)   sed -n '2,12p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "Unknown argument: $1" >&2; exit 2 ;;
    esac
done
[ -n "$game_data" ] && [ -n "$output" ] || { echo "--game-data and --output are required" >&2; exit 2; }

game_data="$(realpath "$game_data")"
sdk="$(realpath "${REXSDK_DIR:-$repo_root/ReXGlue}")"
cc="${CC:-clang-20}"
cxx="${CXX:-clang++-20}"

for file in default.xex fifadllzf.xex; do
    [ -f "$game_data/$file" ] || { echo "$file was not found in $game_data" >&2; exit 1; }
done
[ -f "$sdk/CMakeLists.txt" ] || { echo "ReXGlue source was not found: $sdk" >&2; exit 1; }
for tool in cmake ninja "$cc" "$cxx"; do
    command -v "$tool" >/dev/null || { echo "$tool not found on PATH" >&2; exit 1; }
done

mkdir -p "$workspace" "$output"
workspace="$(realpath "$workspace")"
output="$(realpath "$output")"
project="$workspace/WorldCup2010Rex"

echo "[1/6] Building the ReXGlue code generator..."
codegen="$sdk/out/linux-amd64/Release/rexglue"
if [ ! -x "$codegen" ]; then
    cmake -S "$sdk" --preset linux-amd64 \
        -DCMAKE_C_COMPILER="$cc" -DCMAKE_CXX_COMPILER="$cxx"
    cmake --build "$sdk/out/build/linux-amd64" --config Release --target rexglue --parallel "$jobs"
fi
[ -x "$codegen" ] || codegen="$sdk/out/linux-amd64/rexglue"
[ -x "$codegen" ] || { echo "ReXGlue code generator not found under $sdk/out/linux-amd64" >&2; exit 1; }

echo "[2/6] Preparing workspace and manifest..."
mkdir -p "$project"
# The manifest is written below with the real game path; never copy the placeholder one.
(cd "$template" && find . -mindepth 1 -maxdepth 1 ! -name worldcup2010_manifest.toml -exec cp -r {} "$project/" \;)

manifest="$project/worldcup2010_manifest.toml"
manifest_new="$(cat <<EOF
[project]
name = "worldcup2010"
sdk_version = "0.10.0"
game_root = "$game_data"

[entrypoint]
file_path = "$game_data/default.xex"
out_directory_path = "generated/default"
includes = ["config/default_overrides.toml"]

[[modules]]
guest_path = "game:\\\\fifadllzf.xex"
file_path = "$game_data/fifadllzf.xex"
out_directory_path = "generated/fifadllzf_xex"
includes = ["config/fifadllzf_overrides.toml"]
EOF
)"
if [ ! -f "$manifest" ] || [ "$(cat "$manifest")" != "$manifest_new" ]; then
    printf '%s\n' "$manifest_new" > "$manifest"
fi

echo "[3/6] Generating code (about 10 minutes the first time)..."
# Codegen is skipped when the manifest, the generator, the game executables and
# the override files are all unchanged since the last successful run.
fingerprint="$(cat "$manifest" "$codegen" "$game_data"/*.xex "$project"/config/* | sha256sum | cut -d' ' -f1)"
stamp="$project/codegen-inputs.sha256"
if [ ! -f "$stamp" ] || [ "$(cat "$stamp")" != "$fingerprint" ] \
   || [ ! -f "$project/generated/default/sources.cmake" ] \
   || [ ! -f "$project/generated/fifadllzf_xex/sources.cmake" ]; then
    rm -f "$stamp"
    rm -rf "$project/generated/default" "$project/generated/fifadllzf_xex"
    (cd "$project" && "$codegen" --log-file "$workspace/codegen.log" codegen "$manifest")
    printf '%s\n' "$fingerprint" > "$stamp"
fi

echo "[4/6] Configuring build..."
build_dir="$project/out/build/$preset"
(cd "$project" && cmake --preset "$preset" \
    "-DREXSDK_DIR=$sdk" \
    "-DREXGLUE_OUTPUT_DIRECTORY=$build_dir/runtime" \
    "-DCMAKE_C_COMPILER=$cc" "-DCMAKE_CXX_COMPILER=$cxx" \
    -DCMAKE_C_FLAGS=-mssse3 -DCMAKE_CXX_FLAGS=-mssse3)

echo "[5/6] Compiling 2010 FIFA World Cup..."
(cd "$project" && cmake --build --preset "$preset" --parallel "$jobs")

echo "[6/6] Installing game binaries..."
exe="$build_dir/FIFA World Cup 2010"
[ -f "$exe" ] || { echo "The build finished but '$exe' was not found." >&2; exit 1; }
cp -f "$exe" "$output/"
find "$build_dir" -maxdepth 1 -name '*.so*' -exec cp -af {} "$output/" \;
find "$build_dir/runtime" -maxdepth 1 -name '*.so*' -exec cp -af {} "$output/" \;

sound="$repo_root/sounds/Sequence 01.wav"
if [ -f "$sound" ]; then
    mkdir -p "$output/GameData/metadata/sounds"
    cp -f "$sound" "$output/GameData/metadata/sounds/achievement_unlock.wav"
fi

echo "Build complete: $output"
