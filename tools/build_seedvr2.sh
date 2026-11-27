#!/usr/bin/env bash
set -euo pipefail
project="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
system="$project/.Data/System/Seedvr2"
proxy="${HTTPS_PROXY:-http://127.0.0.1:7890}"
source_dir="$system/source"
mkdir -p "$source_dir/ggml"
if [[ ! -f "$source_dir/src/pipeline/seedvr2.cpp" ]]; then
  curl --proxy "$proxy" -fL --retry 2 https://codeload.github.com/leejet/stable-diffusion.cpp/tar.gz/fb08d3c2d2fdd99ca57d6e0a4427076955275bc3 -o "$system/source.tar.gz"
  tar -xzf "$system/source.tar.gz" --strip-components=1 -C "$source_dir"
fi
if [[ ! -f "$source_dir/ggml/CMakeLists.txt" ]]; then
  curl --proxy "$proxy" -fL --retry 2 https://codeload.github.com/leejet/ggml/tar.gz/1e5639ec8f3aa05c17ecddb039b86a09134ff03c -o "$system/ggml.tar.gz"
  tar -xzf "$system/ggml.tar.gz" --strip-components=1 -C "$source_dir/ggml"
fi
cmake -S "$source_dir" -B "$system/build/vulkan" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DSD_VULKAN=ON -DSD_BUILD_EXAMPLES=ON -DSD_WEBP=OFF -DSD_WEBM=OFF "$@"
cmake --build "$system/build/vulkan" --target sd-cli --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-4}"

mkdir -p "$system/bin"
cp "$system/build/vulkan/bin/sd-cli" "$system/bin/sd-cli.new"
mv "$system/bin/sd-cli.new" "$system/bin/sd-cli"
