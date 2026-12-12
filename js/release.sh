#!/usr/bin/env bash
# Build and lint @moq/obs, then pack it (`dry-run`) or publish it to npm (`publish <tag>`).
set -euo pipefail
cd "$(dirname "$0")"

name=$(node -p 'require("./package.json").name')
version=$(node -p 'require("./package.json").version')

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
        err=$(mktemp)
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

bun run build
# npm only packs files inside js/, and the dual license must ship with the package.
cp ../LICENSE-MIT ../LICENSE-APACHE .
bun x publint --strict .

if [[ $mode == dry-run ]]; then
    npm pack --dry-run
else
    # Trusted publishing: npm exchanges the workflow's OIDC token, and publishConfig adds provenance.
    npm publish
fi
