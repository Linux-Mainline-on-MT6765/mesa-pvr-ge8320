#!/usr/bin/env bash
set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APKBUILD_TEMPLATE="$REPO_DIR/packaging/apk/APKBUILD"
OUT_DIR="$REPO_DIR/dist/apk/aarch64"
ALPINE_VERSION="edge"
CUSTOM_PKGVER=""
NO_DOCKER=0
ABUILD_KEY=""

usage() {
	cat <<EOF
Usage: $(basename "$0") [options]

Build Mesa for PowerVR GE8320 as Alpine/postmarketOS ARM64 (.apk) packages.
Works locally via Docker (linux/arm64) or directly inside an Alpine/CI container.

Options:
  --alpine VERSION   Alpine image tag for Docker mode (default: edge)
  --out DIR          Output directory for .apk files (default: ./dist/apk/aarch64)
  --pkgver VER       Override Alpine pkgver (default: <VERSION>_git<commit_count>)
  --key FILE         Path to abuild private key (.rsa) for signing
  --no-docker        Run abuild directly on the current Alpine host/CI container
  -h, --help         Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
	case "$1" in
		--alpine)
			ALPINE_VERSION="${2:?--alpine requires a version}"
			shift 2
			;;
		--out)
			OUT_DIR="${2:?--out requires a directory}"
			shift 2
			;;
		--pkgver)
			CUSTOM_PKGVER="${2:?--pkgver requires a value}"
			shift 2
			;;
		--key)
			ABUILD_KEY="${2:?--key requires a file path}"
			shift 2
			;;
		--no-docker)
			NO_DOCKER=1
			shift
			;;
		-h|--help)
			usage
			exit 0
			;;
		*)
			echo "Error: unknown option: $1" >&2
			usage >&2
			exit 1
			;;
	esac
done

if [[ ! -f "$APKBUILD_TEMPLATE" ]]; then
	echo "Error: APKBUILD not found at $APKBUILD_TEMPLATE" >&2
	exit 1
fi

BASE_VER="$(tr -d '[:space:]' < "$REPO_DIR/VERSION" | sed 's/-devel$//')"
if [[ -n "$CUSTOM_PKGVER" ]]; then
	PKGVER="$CUSTOM_PKGVER"
else
	COMMIT_COUNT="$(git -C "$REPO_DIR" rev-list --count HEAD 2>/dev/null || date +%Y%m%d%H%M)"
	PKGVER="${BASE_VER}_git${COMMIT_COUNT}"
fi

mkdir -p "$OUT_DIR"

# Auto-detect native Alpine CI environment if --no-docker wasn't explicitly set
if [[ "$NO_DOCKER" -eq 0 && -f /etc/alpine-release ]] && command -v abuild >/dev/null 2>&1; then
	NO_DOCKER=1
fi

run_native_abuild() {
	local work_dir
	work_dir="$(mktemp -d)"
	trap 'rm -rf "$work_dir"' EXIT

	cp "$APKBUILD_TEMPLATE" "$work_dir/APKBUILD"
	sed -i "s|^pkgver=.*|pkgver=$PKGVER|" "$work_dir/APKBUILD"

	export MESA_SRC_DIR="$REPO_DIR"
	export REPODEST="$work_dir/packages"
	mkdir -p "$REPODEST"

	local abuild_flags="-r"
	if [[ "$(id -u)" -eq 0 ]]; then
		abuild_flags="-F -r"
	fi

	if [[ -n "$ABUILD_KEY" ]]; then
		local abuild_cfg_dir="$HOME/.config/abuild"
		mkdir -p "$abuild_cfg_dir" "$HOME/.abuild"
		cp "$ABUILD_KEY" "$abuild_cfg_dir/key.rsa"
		echo "PACKAGER_PRIVKEY=\"$abuild_cfg_dir/key.rsa\"" > "$abuild_cfg_dir/abuild.conf"
		cp "$abuild_cfg_dir/abuild.conf" "$HOME/.abuild/abuild.conf"
	elif ! ls "$HOME/.config/abuild/"*.rsa "$HOME/.abuild/"*.rsa >/dev/null 2>&1; then
		abuild-keygen -a -n -i
	fi

	(cd "$work_dir" && abuild $abuild_flags)

	find "$REPODEST" -type f \( -name "mesa-pvr-ge8320-*.apk" -o -name "APKINDEX.tar.gz" \) -exec cp -v {} "$OUT_DIR/" \;
}

if [[ "$NO_DOCKER" -eq 1 ]]; then
	echo "==> Building mesa-pvr-ge8320 ($PKGVER) natively with abuild"
	run_native_abuild
else
	if ! command -v docker >/dev/null 2>&1; then
		echo "Error: 'docker' is not installed (and this is not an Alpine host with abuild)." >&2
		exit 1
	fi

	echo "==> Building mesa-pvr-ge8320 ($PKGVER) in Alpine $ALPINE_VERSION (linux/arm64) Docker container"
	echo "    Source: $REPO_DIR"
	echo "    Output: $OUT_DIR"

	if ! docker run --rm --platform linux/arm64 "alpine:$ALPINE_VERSION" true >/dev/null 2>&1; then
		echo "==> Registering arm64 binfmt_misc (QEMU) via tonistiigi/binfmt..."
		docker run --privileged --rm tonistiigi/binfmt --install arm64
	fi

	DOCKER_KEY_MOUNT=()
	DOCKER_KEY_ENV=()
	if [[ -n "$ABUILD_KEY" ]]; then
		ABUILD_KEY_ABS="$(cd "$(dirname "$ABUILD_KEY")" && pwd)/$(basename "$ABUILD_KEY")"
		DOCKER_KEY_MOUNT=(-v "$ABUILD_KEY_ABS:/tmp/abuild-key.rsa:ro")
		DOCKER_KEY_ENV=(-e "ABUILD_KEY_PATH=/tmp/abuild-key.rsa")
	fi

	docker run --rm --platform linux/arm64 \
		-v "$REPO_DIR:/src:ro" \
		-v "$OUT_DIR:/out" \
		"${DOCKER_KEY_MOUNT[@]}" \
		-e "PKGVER=$PKGVER" \
		"${DOCKER_KEY_ENV[@]}" \
		"alpine:$ALPINE_VERSION" \
		sh -eu -c '
			apk add --no-cache abuild sudo
			adduser -D builder
			addgroup builder abuild
			echo "builder ALL=(ALL) NOPASSWD: ALL" > /etc/sudoers.d/builder

			mkdir -p /tmp/apkbuild /tmp/packages
			cp /src/packaging/apk/APKBUILD /tmp/apkbuild/APKBUILD
			sed -i "s|^pkgver=.*|pkgver=${PKGVER}|" /tmp/apkbuild/APKBUILD
			chown -R builder:abuild /tmp/apkbuild /tmp/packages

			su - builder -c "
				set -eu
				if [ -n \"\${ABUILD_KEY_PATH:-}\" ] && [ -f \"\$ABUILD_KEY_PATH\" ]; then
					mkdir -p ~/.config/abuild ~/.abuild
					cp \"\$ABUILD_KEY_PATH\" ~/.config/abuild/key.rsa
					echo \"PACKAGER_PRIVKEY=\\\"\$HOME/.config/abuild/key.rsa\\\"\" > ~/.config/abuild/abuild.conf
					cp ~/.config/abuild/abuild.conf ~/.abuild/abuild.conf
				else
					abuild-keygen -a -n -i
				fi
				cd /tmp/apkbuild
				export MESA_SRC_DIR=/src
				export REPODEST=/tmp/packages
				abuild -r
			"

			find /tmp/packages -type f \( -name "mesa-pvr-ge8320-*.apk" -o -name "APKINDEX.tar.gz" \) -exec cp -v {} /out/ \;
		'
fi

echo ""
echo "==> Done! ARM64 APK packages available in: $OUT_DIR"
ls -lh "$OUT_DIR"/mesa-pvr-ge8320-*.apk
