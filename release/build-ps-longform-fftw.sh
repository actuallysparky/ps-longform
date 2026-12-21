#!/bin/bash
# Build the exact FFTW source shipped with PS Longform.
set -euo pipefail

archive=$1
output=$2
shift 2
mkdir -p "$output"
archive_hash=$(shasum -a 256 "$archive" | cut -d ' ' -f 1)
test "$archive_hash" = 56c932549852cddcfafdab3820b0200c7742675be92179e59e6215b340e26467
source_dir="$output/fftw-3.3.10"
tar -xzf "$archive" -C "$output"

libraries=()
for arch in "$@"; do
    case "$arch" in
        arm64) host=aarch64-apple-darwin; simd=--enable-neon; minimum=11.0 ;;
        x86_64) host=x86_64-apple-darwin; simd=--enable-sse2; minimum=10.10 ;;
        *) echo "Unsupported FFTW architecture: $arch" >&2; exit 1 ;;
    esac

    work="$output/$arch-macos$minimum"
    mkdir -p "$work"
    (
        cd "$work"
        if test -f Makefile; then
            make clean
        fi
        target_flags="-arch $arch -mmacosx-version-min=$minimum"
        # A relative source path keeps FFTW's diagnostic file names portable.
        CC=clang CFLAGS="-O3 $target_flags" LDFLAGS="$target_flags" \
            ../fftw-3.3.10/configure --host="$host" --enable-float "$simd" \
                --enable-static --disable-shared --disable-fortran --disable-dependency-tracking
        make -j 8
    )
    libraries+=("$work/.libs/libfftw3f.a")
done

mkdir -p "$output/include" "$output/lib"
cp "$source_dir/api/fftw3.h" "$output/include/"
lipo -create "${libraries[@]}" -output "$output/lib/libfftw3f.a"
