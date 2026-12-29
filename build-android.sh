#!/usr/bin/env bash
set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ABI="arm64-v8a"
API_LEVEL="33"
NDK_DIR=""
OUT_DIR=""
BUILD_DIR=""
TOOLS_IMAGE="mesa-pvr-clc-tools:alpine"
ALPINE_VERSION="edge"
REBUILD_TOOLS=0
BUILD_TYPE="release"
OPT_LEVEL="2"
CPU=""
USE_CCACHE=1
HOST_TOOLS_DIR="$REPO_DIR/.cache/android-host-tools"

usage() {
	cat <<EOF
Usage: $(basename "$0") [options]

Cross-compile Mesa PowerVR Gallium (EGL/GLES1/GLES2 + GBM) for Android/Waydroid.
Builds the host precompilers (mesa_clc, vtn_bindgen2, pco_clc, pdsc_precomp) once
in an Alpine Docker image, then cross-compiles Mesa with Meson + Android NDK.

Output layout (matches Waydroid's /var/lib/waydroid/overlay/vendor/ tree):
  <out>/<libdir>/libgallium_dri.so
  <out>/<libdir>/libgbm_mesa.so
  <out>/<libdir>/dri_gbm.so
  <out>/<libdir>/egl/libEGL_mesa.so        (SONAME: libEGL.so)
  <out>/<libdir>/egl/libGLESv1_CM_mesa.so  (SONAME: libGLESv1_CM.so)
  <out>/<libdir>/egl/libGLESv2_mesa.so     (SONAME: libGLESv2.so)

Options:
  --abi ABI          Target ABI: arm64-v8a (default) or armeabi-v7a
  --api LEVEL        Android API level (default: 33 / Android 13)
  --ndk DIR          Path to Android NDK (auto-detected if omitted)
  --out DIR          Output directory (default: ./dist/android/<abi>)
  --build-dir DIR    Meson build directory; must be outside the source tree
                     (default: /tmp/build-mesa-android-<abi>)
  --cpu CPU          Optional -mcpu= flag (e.g. cortex-a53)
  --buildtype TYPE   Meson buildtype (default: release)
  --alpine VERSION   Alpine tag for precompiler Docker image (default: edge)
  --rebuild-tools    Rebuild the host precompiler Docker image
  --no-ccache        Disable ccache for Android compilation
  -h, --help         Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
	case "$1" in
		--abi)
			ABI="${2:?--abi requires a value}"
			shift 2
			;;
		--api)
			API_LEVEL="${2:?--api requires a level}"
			shift 2
			;;
		--ndk)
			NDK_DIR="${2:?--ndk requires a directory}"
			shift 2
			;;
		--out)
			OUT_DIR="${2:?--out requires a directory}"
			shift 2
			;;
		--build-dir)
			BUILD_DIR="${2:?--build-dir requires a directory}"
			shift 2
			;;
		--cpu)
			CPU="${2:?--cpu requires a value}"
			shift 2
			;;
		--buildtype)
			BUILD_TYPE="${2:?--buildtype requires a value}"
			shift 2
			;;
		--alpine)
			ALPINE_VERSION="${2:?--alpine requires a version}"
			shift 2
			;;
		--rebuild-tools)
			REBUILD_TOOLS=1
			shift
			;;
		--no-ccache)
			USE_CCACHE=0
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

case "$ABI" in
	arm64-v8a)
		CLANG_TRIPLE="aarch64-linux-android"
		CPU_FAMILY="aarch64"
		MESON_CPU="armv8"
		LIBDIR="lib64"
		;;
	armeabi-v7a)
		CLANG_TRIPLE="armv7a-linux-androideabi"
		CPU_FAMILY="arm"
		MESON_CPU="armv7"
		LIBDIR="lib"
		;;
	*)
		echo "Error: unsupported ABI '$ABI' (expected arm64-v8a or armeabi-v7a)" >&2
		exit 1
		;;
esac

if [[ -z "$OUT_DIR" ]]; then
	OUT_DIR="$REPO_DIR/dist/android/$ABI"
fi
if [[ -z "$BUILD_DIR" ]]; then
	BUILD_DIR="/tmp/build-mesa-android-$ABI"
fi

# src/imagination/pdsc/meson.build passes meson.project_build_root() to
# include_directories(), which Meson rejects if the build dir is inside REPO_DIR.
ABS_BUILD_DIR="$(realpath -m "$BUILD_DIR")"
ABS_REPO_DIR="$(realpath -m "$REPO_DIR")"
case "$ABS_BUILD_DIR" in
	"$ABS_REPO_DIR"|"$ABS_REPO_DIR"/*)
		echo "Error: --build-dir ($ABS_BUILD_DIR) must be outside the source tree ($ABS_REPO_DIR)" >&2
		exit 1
		;;
esac

detect_ndk() {
	local candidate
	for candidate in "${ANDROID_NDK_HOME:-}" "${ANDROID_NDK_ROOT:-}" "/opt/android-ndk"; do
		if [[ -n "$candidate" && -d "$candidate/toolchains/llvm/prebuilt/linux-x86_64/bin" ]]; then
			echo "$candidate"
			return 0
		fi
	done

	local sdk_root
	for sdk_root in "${ANDROID_HOME:-}" "${ANDROID_SDK_ROOT:-}" "/opt/android-sdk"; do
		if [[ -n "$sdk_root" && -d "$sdk_root/ndk" ]]; then
			candidate="$(find "$sdk_root/ndk" -mindepth 1 -maxdepth 1 -type d | sort -V | tail -n 1)"
			if [[ -n "$candidate" && -d "$candidate/toolchains/llvm/prebuilt/linux-x86_64/bin" ]]; then
				echo "$candidate"
				return 0
			fi
		fi
	done
	return 1
}

if [[ -z "$NDK_DIR" ]]; then
	if ! NDK_DIR="$(detect_ndk)"; then
		echo "Error: Android NDK not found. Pass --ndk DIR or install android-ndk / sdkmanager 'ndk;28.2.13676358'." >&2
		exit 1
	fi
fi

TOOLCHAIN_BIN="$NDK_DIR/toolchains/llvm/prebuilt/linux-x86_64/bin"
CC_BIN="$TOOLCHAIN_BIN/${CLANG_TRIPLE}${API_LEVEL}-clang"
CXX_BIN="$TOOLCHAIN_BIN/${CLANG_TRIPLE}${API_LEVEL}-clang++"
AR_BIN="$TOOLCHAIN_BIN/llvm-ar"
STRIP_BIN="$TOOLCHAIN_BIN/llvm-strip"

if [[ ! -x "$CC_BIN" ]]; then
	echo "Error: compiler not found: $CC_BIN" >&2
	exit 1
fi

for cmd in meson ninja docker; do
	if ! command -v "$cmd" >/dev/null 2>&1; then
		echo "Error: required tool '$cmd' is not installed." >&2
		exit 1
	fi
done

echo "==> Building Mesa PowerVR Gallium for Android"
echo "    Source:   $REPO_DIR"
echo "    NDK:      $NDK_DIR"
echo "    Target:   $ABI (API $API_LEVEL, $LIBDIR)"
echo "    Build:    $ABS_BUILD_DIR"
echo "    Output:   $OUT_DIR/$LIBDIR"

# Step 1: Ensure host precompilers Docker image exists
if [[ "$REBUILD_TOOLS" -eq 1 ]] || ! docker image inspect "$TOOLS_IMAGE" >/dev/null 2>&1; then
	echo "==> Building host precompilers image ($TOOLS_IMAGE)..."
	BUILD_CONTAINER="mesa-pvr-clc-build-$$"
	trap 'docker rm -f "$BUILD_CONTAINER" >/dev/null 2>&1 || true' EXIT
	docker run --name "$BUILD_CONTAINER" \
		-v "$REPO_DIR:/src:ro" \
		"alpine:$ALPINE_VERSION" \
		sh -eu -c '
			apk add --no-cache build-base clang lld llvm llvm-dev clang-dev \
				libclc-dev spirv-llvm-translator-dev spirv-tools-dev glslang-dev \
				meson ninja python3 py3-mako py3-yaml py3-packaging bison flex \
				pkgconf zlib-dev zstd-dev expat-dev libdrm-dev vulkan-loader-dev elfutils-dev
			meson setup /tmp/build-clc /src \
				--prefix=/usr/local \
				-Dvulkan-drivers=imagination \
				-Dmesa-clc=enabled -Dinstall-mesa-clc=true \
				-Dprecomp-compiler=enabled -Dinstall-precomp-compiler=true \
				-Dgallium-drivers= \
				-Dopengl=false -Dgles1=disabled -Dgles2=disabled \
				-Degl=disabled -Dgbm=disabled -Dglx=disabled \
				-Dplatforms= -Dbuild-tests=false
			ninja -C /tmp/build-clc \
				src/compiler/clc/mesa_clc \
				src/compiler/spirv/vtn_bindgen2 \
				src/imagination/pco/uscgen/pco_clc \
				src/imagination/pdsc/pdsc_precomp
			cp /tmp/build-clc/src/compiler/clc/mesa_clc \
				/tmp/build-clc/src/compiler/spirv/vtn_bindgen2 \
				/tmp/build-clc/src/imagination/pco/uscgen/pco_clc \
				/tmp/build-clc/src/imagination/pdsc/pdsc_precomp \
				/usr/local/bin/
			rm -rf /tmp/build-clc
		'
	docker commit "$BUILD_CONTAINER" "$TOOLS_IMAGE" >/dev/null
	docker rm "$BUILD_CONTAINER" >/dev/null
fi

# Step 2: Generate wrapper scripts for host precompilers
mkdir -p "$HOST_TOOLS_DIR" "$ABS_BUILD_DIR" "$OUT_DIR"
for tool in mesa_clc vtn_bindgen2 pco_clc pdsc_precomp; do
	cat > "$HOST_TOOLS_DIR/$tool" <<EOF
#!/bin/sh
set -e
ENV_ARGS=""
[ -n "\${PCO_DEBUG+x}" ] && ENV_ARGS="\$ENV_ARGS -e PCO_DEBUG=\$PCO_DEBUG"
[ -n "\${PCO_COISSUE+x}" ] && ENV_ARGS="\$ENV_ARGS -e PCO_COISSUE=\$PCO_COISSUE"
exec docker run --rm -u "\$(id -u):\$(id -g)" \\
	-v "$ABS_REPO_DIR:$ABS_REPO_DIR:ro" \\
	-v "$ABS_BUILD_DIR:$ABS_BUILD_DIR" \\
	-w "\$PWD" \\
	\$ENV_ARGS \\
	"$TOOLS_IMAGE" "$tool" "\$@"
EOF
	chmod +x "$HOST_TOOLS_DIR/$tool"
done

# Step 3: Write Meson cross file
CROSS_FILE="$REPO_DIR/.cache/android-${ABI}-api${API_LEVEL}.ini"
mkdir -p "$(dirname "$CROSS_FILE")"

C_BIN_ARRAY="'$CC_BIN'"
CPP_EXTRA="'-fno-exceptions', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables', '--start-no-unused-arguments', '-static-libstdc++', '--end-no-unused-arguments'"
if [[ -n "$CPU" ]]; then
	C_BIN_ARRAY="$C_BIN_ARRAY, '-mcpu=$CPU'"
	CPP_EXTRA="'-mcpu=$CPU', $CPP_EXTRA"
fi

if [[ "$USE_CCACHE" -eq 1 ]] && command -v ccache >/dev/null 2>&1; then
	C_ARRAY="['ccache', $C_BIN_ARRAY]"
	CPP_ARRAY="['ccache', '$CXX_BIN', $CPP_EXTRA]"
else
	C_ARRAY="[$C_BIN_ARRAY]"
	CPP_ARRAY="['$CXX_BIN', $CPP_EXTRA]"
fi

cat > "$CROSS_FILE" <<EOF
[binaries]
ar = '$AR_BIN'
c = $C_ARRAY
cpp = $CPP_ARRAY
c_ld = 'lld'
cpp_ld = 'lld'
strip = '$STRIP_BIN'

[host_machine]
system = 'android'
cpu_family = '$CPU_FAMILY'
cpu = '$MESON_CPU'
endian = 'little'
EOF

# Step 4: Configure and build Mesa
echo "==> Configuring Meson cross-build..."
rm -rf "$ABS_BUILD_DIR"
mkdir -p "$ABS_BUILD_DIR"
PATH="$HOST_TOOLS_DIR:$PATH" meson setup "$ABS_BUILD_DIR" "$REPO_DIR" \
	--cross-file "$CROSS_FILE" \
	--prefix=/vendor \
	--libdir="$LIBDIR" \
	-Dplatforms=android \
	-Dplatform-sdk-version="$API_LEVEL" \
	-Dandroid-stub=true \
	-Dandroid-libbacktrace=disabled \
	-Dgallium-drivers=powervr \
	-Dvulkan-drivers= \
	-Dmesa-clc=system \
	-Dprecomp-compiler=system \
	-Dllvm=disabled \
	-Dallow-fallback-for=libdrm \
	-Dxmlconfig=disabled \
	-Dexpat=disabled \
	-Dzstd=disabled \
	-Degl=enabled \
	-Dgbm=enabled \
	-Dgbm-backends-path="/vendor/$LIBDIR" \
	-Degl-native-platform=android \
	-Dgles1=enabled \
	-Dgles2=enabled \
	-Dopengl=false \
	-Dglvnd=disabled \
	-Dglx=disabled \
	-Dunversion-libgallium=true \
	-Dvalgrind=disabled \
	-Dlibunwind=disabled \
	-Dbuild-tests=false \
	-Dbuildtype="$BUILD_TYPE" \
	-Doptimization="$OPT_LEVEL" \
	-Db_ndebug=if-release

echo "==> Compiling Mesa..."
ninja -C "$ABS_BUILD_DIR"

# Step 5: Install into staging dir (strips build-time RUNPATH) and lay out for Waydroid overlay
STAGE_DIR="$(mktemp -d)"
trap 'rm -rf "$STAGE_DIR"' EXIT
DESTDIR="$STAGE_DIR" meson install --no-rebuild -C "$ABS_BUILD_DIR" >/dev/null

DEST_LIB="$OUT_DIR/$LIBDIR"
DEST_EGL="$DEST_LIB/egl"
rm -rf "$DEST_LIB"
mkdir -p "$DEST_EGL"

cp "$STAGE_DIR/vendor/$LIBDIR/libgallium_dri.so" "$DEST_LIB/libgallium_dri.so"
cp "$STAGE_DIR/vendor/$LIBDIR/libgbm_mesa.so" "$DEST_LIB/libgbm_mesa.so"
cp "$STAGE_DIR/vendor/$LIBDIR/gbm/dri_gbm.so" "$DEST_LIB/dri_gbm.so"
cp "$STAGE_DIR/vendor/$LIBDIR/libEGL.so" "$DEST_EGL/libEGL_mesa.so"
cp "$STAGE_DIR/vendor/$LIBDIR/libGLESv1_CM.so" "$DEST_EGL/libGLESv1_CM_mesa.so"
cp "$STAGE_DIR/vendor/$LIBDIR/libGLESv2.so" "$DEST_EGL/libGLESv2_mesa.so"

"$STRIP_BIN" --strip-unneeded "$DEST_LIB"/*.so "$DEST_EGL"/*.so

echo ""
echo "==> Done! Waydroid vendor overlay files available in: $DEST_LIB"
ls -lh "$DEST_LIB"/*.so "$DEST_EGL"/*.so
echo ""
echo "To deploy to Waydroid:"
echo "  sudo cp -a $DEST_LIB/* /var/lib/waydroid/overlay/vendor/$LIBDIR/"
echo "  # Ensure /var/lib/waydroid/waydroid.cfg [properties] contains:"
echo "  #   ro.hardware.gralloc = minigbm_gbm_mesa"
echo "  #   ro.hardware.egl = mesa"
echo "  #   debug.hwui.renderer = opengl"
