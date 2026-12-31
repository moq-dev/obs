#!/usr/bin/env bash
# Build and lint @moq/obs, then pack it (`dry-run`) or publish it to npm (`publish <tag>`).
set -euo pipefail
cd "$(dirname "$0")"

name=$(node -p 'require("./package.json").name')
version=$(node -p 'require("./package.json").version')

# @moq/obs shares moq's minor version, which its @moq/* dependencies name. Only the patch is its own.
node -e '
const { version, dependencies } = require("./package.json");
const minor = (v) => v.replace(/^[~^]/, "").split(".").slice(0, 2).join(".");
const moq = Object.entries(dependencies).filter(([name]) => name.startsWith("@moq/"));
const off = moq.filter(([, range]) => minor(range) !== minor(version));
if (!moq.length || off.length) {
    console.error(`@moq/obs ${version} must share the minor version of its @moq/* dependencies: ${moq.map((d) => d.join(" ")).join(", ") || "none found"}`);
    process.exit(1);
}'

# Build beside js/ so the shared tsconfig and workspace dependencies resolve.
stage=$(mktemp -d "$PWD/../.release.XXXXXXXX")
trap 'rm -rf "$stage"' EXIT

mode=${1:-}
case $mode in
    dry-run) ;;
    publish)
        tag=${2:-}
        if [[ $tag != "js-v$version" ]]; then
            echo "tag '$tag' does not match $name@$version (expected js-v$version)" >&2
            exit 1
        fi
        # Reruns of a tag that already published skip; any registry failure but a 404 is fatal.
        err="$stage/npm-view.err"
        if published=$(npm view "$name@$version" version 2>"$err"); then
            if [[ -n $published ]]; then
                echo "$name@$version is already published, skipping"
                exit 0
            fi
        elif ! grep -q "code E404" "$err"; then
            cat "$err" >&2
            exit 1
        fi
        ;;
    *)
        echo "usage: $0 dry-run | publish <tag>" >&2
        exit 2
        ;;
esac

# Pack fresh output without touching local dist/ or old license copies.
cp -R src package.json README.md tsconfig*.json ../LICENSE-MIT ../LICENSE-APACHE "$stage/"
if [[ -e "$PWD/node_modules" ]]; then
    ln -s "$PWD/node_modules" "$stage/node_modules"
fi
cd "$stage"
bun run build
bun x publint --strict .

if [[ $mode == dry-run ]]; then
    npm pack --dry-run
else
    # Trusted publishing: npm exchanges the workflow's OIDC token, and publishConfig adds provenance.
    # Name the tag: by default npm refuses to move `latest` to a version lower than one already published.
    npm publish --tag latest
fi
