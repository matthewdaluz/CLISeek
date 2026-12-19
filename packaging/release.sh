#!/usr/bin/env bash
# Build and test as the caller in a rootless Podman container.
set -euo pipefail
cd "$(dirname "$0")/.."
if [[ $(uname -m) != x86_64 || $(id -u) == 0 ]]; then
    echo "Build as a regular user on x86-64 Linux." >&2
    exit 1
fi
mkdir -p build/static dist
podman build -t localhost/cliseek-build -f packaging/Containerfile packaging
podman run --rm --network=none --userns=keep-id --security-opt label=disable \
    -v "$PWD:/work:ro" -v "$PWD/build/static:/work/build/static:rw" \
    localhost/cliseek-build sh -ec '
        cmake -G Ninja -S . -B build/static -DCMAKE_BUILD_TYPE=Release -DCLISEEK_STATIC=ON -DBUILD_TESTING=ON
        cmake --build build/static -j 4
        ctest --test-dir build/static --output-on-failure
        strip -o build/static/CLISeek.stripped build/static/CLISeek
        if readelf -d build/static/CLISeek.stripped | grep -q NEEDED; then
            echo "Release has shared library dependencies" >&2
            exit 1
        fi
    '

stage=$(mktemp -d dist/.stage.XXXXXXXX)
trap 'rm -rf -- "$stage"' EXIT
folder="$stage/CLISeek"
mkdir -m 700 "$folder" "$folder/ChatHistory"
install -m 755 build/static/CLISeek.stripped "$folder/CLISeek"
cp README.md LICENSE "$folder/"
cp -R packaging/notices "$folder/"
# Initialize a new, isolated folder, never package the developer's settings or chats.
"$folder/CLISeek" </dev/null >/dev/null
test "$(cat "$folder/apikey.conf")" = 'api_key='
test "$(cat "$folder/rootpassword.conf")" = 'enable_sudo=false'

mkdir -p "$stage/CLISeek-source"/{src,tests,packaging}
cp README.md LICENSE CMakeLists.txt .gitignore .clang-format "$stage/CLISeek-source/"
cp src/*.cpp src/*.hpp "$stage/CLISeek-source/src/"
cp tests/fixture.cpp tests/integration.py "$stage/CLISeek-source/tests/"
cp -R packaging/Containerfile packaging/release.sh packaging/notices "$stage/CLISeek-source/packaging/"
archive() {
    tar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner \
        -C "$stage" -cf - "$1" | gzip -n > "$stage/$2.tar.gz"
    mv "$stage/$2.tar.gz" dist/
}
archive CLISeek CLISeek-linux-x86_64
archive CLISeek-source CLISeek-source
(cd dist && sha256sum CLISeek-linux-x86_64.tar.gz CLISeek-source.tar.gz > SHA256SUMS)
if [[ ! -e dist/CLISeek ]]; then
    mv "$folder" dist/
else
    echo "Kept the existing dist/CLISeek folder intact. Extract the new release into a fresh folder."
fi
echo "Release and source archives are in dist/"
