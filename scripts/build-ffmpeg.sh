#!/usr/bin/env bash
# Download the FFmpeg source and build third_party/ffmpeg/libavformat.a.
set -eo pipefail
version=6.1.5
# Checked against ffmpeg.org's release signature,
# key FCF986EA15E6E293A5644F10B4322F04D67658D8.
sha256=b8c8e926b948c14df1264cd0beac1c773df9170ac9cac97bdf1275cd3d385902
url=https://ffmpeg.org/releases/ffmpeg-$version.tar.gz

root=$(cd "$(dirname "$0")/.." && pwd -P)
dir=$root/third_party/ffmpeg
tarball=$dir/ffmpeg-$version.tar.gz
output=$dir/libavformat.a
usage() {
    cat <<'USAGE'
Usage: scripts/build-ffmpeg.sh [--docker|--native] [--jobs N]

Downloads the FFmpeg source (15 MB), checks its SHA-256 and builds
third_party/ffmpeg/libavformat.a with the demuxers that the vehicle's own
library lacks. Run it once before scripts/build.sh.

An interrupted download resumes on the next run. You can also download the
archive yourself and put it in third_party/ffmpeg.
An existing libavformat.a is kept: delete it to rebuild.
Linux x86_64 uses the native toolchain by default. Other hosts use Docker.
USAGE
}
die() { printf '%s\n' "$*" >&2; exit 2; }

mode=docker
if [[ $(uname -s) == Linux && $(uname -m) == x86_64 ]]; then mode=native; fi
jobs=${CMAKE_BUILD_PARALLEL_LEVEL:-4}
while (( $# )); do
    case "$1" in
        --docker) mode=docker ;;
        --native) mode=native ;;
        --jobs) [[ -n $2 ]] || die 'Missing --jobs value'; jobs=$2; shift ;;
        -h|--help) usage; exit 0 ;;
        *) usage >&2; die "Unexpected argument: $1" ;;
    esac
    shift
done
[[ $jobs =~ ^[1-9][0-9]*$ ]] || die '--jobs requires a positive integer'
if [[ -e $output ]]; then
    printf '%s already exists. Delete it to rebuild.\n' "$output"
    exit 0
fi
if [[ $mode == native ]]; then
    [[ $(uname -s) == Linux && $(uname -m) == x86_64 ]] || die 'Use --docker on this host'
else
    command -v docker >/dev/null || die 'Docker is required for --docker'
fi

mkdir -p "$dir"
if [[ ! -f $tarball ]]; then
    command -v curl >/dev/null || die "curl is required, or download $url to $dir yourself"
    # The server can stall. Give up on a slow connection and resume.
    for attempt in 1 2 3 4 5; do
        if curl -fL --proto '=https' --connect-timeout 20 --speed-limit 1024 --speed-time 20 \
            -C - -o "$tarball.part" "$url"; then
            mv "$tarball.part" "$tarball"
            break
        fi
        printf 'Download attempt %s failed.\n' "$attempt" >&2
        sleep 2
    done
    [[ -f $tarball ]] || die "Could not download $url. Run this script again to resume."
fi
if command -v sha256sum >/dev/null; then
    actual=$(sha256sum "$tarball")
else
    actual=$(shasum -a 256 "$tarball")
fi
[[ ${actual%% *} == "$sha256" ]] || die "SHA-256 mismatch. Delete $tarball and run this script again."

# Arguments: directory holding the archive, version, jobs.
# The source is unpacked in /tmp, which is much faster than a Docker mount.
# FFmpeg leaves the last three objects out of static builds. They are needed
# here because the vehicle's shared libavcodec does not export their symbols.
compile='set -e
src=$(mktemp -d)
trap "rm -rf -- \"$src\"" EXIT
tar -xzf "$1/ffmpeg-$2.tar.gz" -C "$src"
cd "$src/ffmpeg-$2"
./configure --disable-everything --disable-autodetect --disable-shared \
    --enable-static --enable-pic --disable-debug --disable-doc \
    --disable-programs --disable-avdevice --disable-avfilter \
    --disable-swscale --disable-swresample --disable-x86asm \
    --enable-network --enable-openssl --enable-demuxer=mov,hls,mpegts,aac,flv \
    --enable-protocol=http,https --enable-zlib
extra="libavformat/ac3_channel_layout_tab.o libavformat/mpegaudiotabs.o libavformat/to_upper4.o"
make -j"$3" libavformat/libavformat.a $extra
ar rcs libavformat/libavformat.a $extra
cp libavformat/libavformat.a "$1/libavformat.a.part"'

if [[ $mode == docker ]]; then
    image=${ALLPLAY_BUILD_IMAGE:-local/allplay-tesla:native}
    if ! docker image inspect "$image" >/dev/null 2>&1; then
        docker build --platform linux/amd64 -t "$image" - < "$root/Dockerfile"
    fi
    docker run --rm --platform linux/amd64 --network none \
        -v "$dir:/work" -e HOME=/tmp --user "$(id -u):$(id -g)" \
        "$image" bash -c "$compile" compile /work "$version" "$jobs"
else
    bash -c "$compile" compile "$dir" "$version" "$jobs"
fi
mv "$output.part" "$output"
printf 'Built %s\n' "$output"
