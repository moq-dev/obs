#!/usr/bin/env bash
# Build and check moq-ingest releases. .github/workflows/release-ingest.yml runs every command here.
#   version [tag]    print the crate version, requiring tag to be ingest-v<version>
#   package <target> build dist/moq-ingest-v<version>-<target>.tar.gz, then unpack and run it
#   build <target>   package's build step, run inside its container on Linux
set -euo pipefail
cd "$(dirname "$0")/.."

# deploy/aws/cloudformation.yaml boots this OS. Building on it caps the glibc requirement at 2.34.
linux_image=public.ecr.aws/amazonlinux/amazonlinux:2023

# Only plain releases: every published version also moves the image's `latest` tag.
version=$(sed -n 's/^version = "\([0-9]*\.[0-9]*\.[0-9]*\)"$/\1/p' ingest/Cargo.toml)
if [[ ! $version =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
    echo "ingest/Cargo.toml needs one <major>.<minor>.<patch> version, got '$version'" >&2
    exit 1
fi

usage() {
    echo "usage: $0 version [tag] | package <target> | build <target>" >&2
    exit 2
}

build() {
    local target=$1 stage
    cargo build --release --locked -p moq-ingest --target "$target"
    stage=$(mktemp -d)
    install -m 0755 "${CARGO_TARGET_DIR:-target}/$target/release/moq-ingest" "$stage"
    install -m 0644 LICENSE-MIT LICENSE-APACHE "$stage"
    mkdir -p dist
    # Without COPYFILE_DISABLE, macOS tar adds `._*` metadata files.
    COPYFILE_DISABLE=1 tar -czf "$(tarball "$target")" -C "$stage" moq-ingest LICENSE-MIT LICENSE-APACHE
    rm -rf "$stage"
}

tarball() {
    echo "dist/moq-ingest-v$version-$1.tar.gz"
}

package() {
    local target=$1 bin
    mkdir -p dist
    case $target in
        *-unknown-linux-gnu)
            docker run --rm -v "$PWD:/src:ro" -v "$PWD/dist:/src/dist" -w /src -e CARGO_TARGET_DIR=/tmp/target \
                "$linux_image" bash -euo pipefail -c '
                    dnf install -y -q gcc gzip tar
                    curl --proto "=https" --tlsv1.2 -sSf https://sh.rustup.rs | sh -s -- -y --default-toolchain none
                    . "$HOME/.cargo/env"
                    ingest/release.sh build "$1"
                ' build "$target"
            # A clean container, so a library that only the build installed fails here.
            # Unpack exactly as cloudformation.yaml does for BinaryUrl.
            docker run --rm -v "$PWD:/src:ro" -w /src "$linux_image" bash -euo pipefail -c '
                dnf install -y -q gzip tar
                tar -xzf "$1" -C /usr/local/bin moq-ingest
                /usr/local/bin/moq-ingest --config ingest/config.example.toml --check-config
            ' smoke "$(tarball "$target")"
            ;;
        *-apple-darwin)
            build "$target"
            bin=$(mktemp -d)
            tar -xzf "$(tarball "$target")" -C "$bin" moq-ingest
            "$bin/moq-ingest" --config ingest/config.example.toml --check-config
            rm -rf "$bin"
            ;;
        *) usage ;;
    esac
}

case "${1:-} $#" in
    "version 1") echo "$version" ;;
    "version 2")
        if [[ $2 != "ingest-v$version" ]]; then
            echo "tag '$2' does not match moq-ingest $version (expected ingest-v$version)" >&2
            exit 1
        fi
        echo "$version"
        ;;
    "package 2") package "$2" ;;
    "build 2") build "$2" ;;
    *) usage ;;
esac
