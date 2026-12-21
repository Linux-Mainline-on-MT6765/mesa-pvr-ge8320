#!/usr/bin/env bash
set -euo pipefail

# Resolve the branch on the host. abuild still gets immutable, checksummed sources.
repo_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
upstream=https://github.com/Linux-Mainline-on-MT6765/mesa-pvr-ge8320.git
ref=refs/heads/tb-x606f/ge8320
pmaports=$(pmbootstrap config aports)
aport="$pmaports/temp/mesa-pvr-ge8320"
template="$repo_dir/packaging/apk/APKBUILD"

if [[ ! -f "$pmaports/pmaports.cfg" ]]; then
	printf 'pmaports directory not found: %s\n' "$pmaports" >&2
	exit 1
fi
if [[ $(git -C "$repo_dir" rev-parse --is-shallow-repository) == true ]]; then
	printf 'A full Mesa clone is required to calculate pkgver.\n' >&2
	exit 1
fi

remote_head=$(git ls-remote --exit-code "$upstream" "$ref")
read -r commit _ <<< "$remote_head"
if [[ ! "$commit" =~ ^[0-9a-f]{40}$ ]]; then
	printf 'Invalid Git revision for %s\n' "$ref" >&2
	exit 1
fi
if ! git -C "$repo_dir" cat-file -e "$commit^{commit}" 2>/dev/null; then
	git -C "$repo_dir" fetch --no-tags --no-recurse-submodules "$upstream" "$commit"
fi
base_ver=$(git -C "$repo_dir" show "$commit:VERSION")
base_ver=${base_ver%-devel}
if [[ ! "$base_ver" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
	printf 'Unexpected Mesa version: %s\n' "$base_ver" >&2
	exit 1
fi
pkgver="${base_ver}_git$(git -C "$repo_dir" rev-list --count "$commit")"
archive="mesa-pvr-ge8320-$commit.tar.gz"

# Reuse the checksum of this exact archive if we already pinned it.
checksum=$(awk -v file="$archive" '$2 == file { print $1; exit }' "$template")
if [[ -z "$checksum" && -f "$aport/APKBUILD" ]]; then
	checksum=$(awk -v file="$archive" '$2 == file { print $1; exit }' "$aport/APKBUILD")
fi
if [[ -z "$checksum" ]]; then
	archive_url="https://codeload.github.com/Linux-Mainline-on-MT6765/mesa-pvr-ge8320/tar.gz/$commit"
	checksum=$(curl --fail --silent --show-error --location "$archive_url" | sha512sum)
	checksum=${checksum%% *}
fi
if [[ ! "$checksum" =~ ^[0-9a-f]{128}$ ]]; then
	printf 'Invalid SHA-512 checksum for %s\n' "$archive" >&2
	exit 1
fi

mkdir -p "$aport"
new_recipe=$(mktemp "$aport/.APKBUILD.XXXXXX")
trap 'rm -f -- "$new_recipe"' EXIT
sed -E \
	-e "s/^pkgver=.*/pkgver=$pkgver/" \
	-e "s/^_commit=.*/_commit=$commit/" \
	-e "s/^[0-9a-f]{128}  mesa-pvr-ge8320-[0-9a-f]{40}\.tar\.gz$/$checksum  $archive/" \
	"$template" > "$new_recipe"
if ! grep -Fxq "$checksum  $archive" "$new_recipe"; then
	printf 'Could not update the checksum in %s\n' "$template" >&2
	exit 1
fi
if ! cmp -s "$new_recipe" "$aport/APKBUILD"; then
	chmod 644 "$new_recipe"
	mv -f -- "$new_recipe" "$aport/APKBUILD"
fi
printf 'mesa-pvr-ge8320 %s (%s) -> %s/APKBUILD\n' "$pkgver" "$commit" "$aport"
