#!/bin/bash
# macOS clonefile requires an absent destination and preserves cache mtimes.
# Stage only Ninja's ordinary object outputs. Leave -MT and -MF unchanged.
set -eu
ccache=$1
shift
args=("$@")
# Keep auxiliary output paths intact. An opaque response file may hide
# compiler options, so it also uses ordinary cache materialization.
for arg in "$@"; do
    case "$arg" in
        @*|-ftime-trace*|--coverage|-fprofile*|-ftest-coverage|-fcoverage*|-gsplit-dwarf*|-save-temps*|-fsave-optimization-record*)
            exec "$ccache" file_clone=false "$@" ;;
    esac
done
for ((i=$#-2; i>=0; --i)); do
    if [[ ${args[i]} == -o && ${args[i+1]} == *.o ]]; then
        output=${args[i+1]}
        stage=$(mktemp -d "${output}.clone.XXXXXX")
        trap 'rm -f "$stage/object.o"; rmdir "$stage"' EXIT
        args[i+1]="$stage/object.o"
        "$ccache" file_clone=true "${args[@]}"
        touch -c "$stage/object.o"
        mv -f "$stage/object.o" "$output"
        exit 0
    fi
done
exec "$ccache" file_clone=false "$@"
