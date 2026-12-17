#!/bin/sh
# Print the Homebrew formula for a release.
#
#   scripts/formula.sh v0.1.0                 # hashes the GitHub tag tarball
#   scripts/formula.sh v0.1.0 file:///x.tgz   # any other tarball URL (local tests)
#
# GITHUB_REPOSITORY (owner/name) defaults to ramz-021002/mpstop.
set -eu
tag=${1:?usage: formula.sh vX.Y.Z [tarball-url]}
repo=${GITHUB_REPOSITORY:-ramz-021002/mpstop}
url=${2:-https://github.com/$repo/archive/refs/tags/$tag.tar.gz}
sha=$(curl -fsSL "$url" | shasum -a 256 | cut -d' ' -f1)
here=$(cd "$(dirname "$0")/.." && pwd)
sed -e "s|@URL@|$url|" -e "s|@SHA256@|$sha|" \
    -e '/^# Template for the formula/d' -e '/^# scripts\/formula.sh fills/d' \
    "$here/packaging/homebrew/mpstop.rb"
