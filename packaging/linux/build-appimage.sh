#!/usr/bin/env bash
# Build a Linux AppImage for AssetStudio Native.
#
# The script installs (or reuses) a CMake install prefix, stages an AppDir,
# runs linuxdeploy to collect shared libraries when available, and invokes
# appimagetool to produce the final .AppImage when available.
set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd "${script_dir}/../.." && pwd)"

usage() {
    cat <<'EOF'
Usage: packaging/linux/build-appimage.sh [options]

Options:
  --build-dir DIR       CMake build directory (default: <repo>/build-release)
  --prefix DIR          Install prefix to stage (default: <build-dir>/install)
  --skip-install        Do not run `cmake --install`; reuse an existing --prefix
  --output DIR          Directory for the generated AppImage (default: <repo>/dist)
  --appdir DIR          AppDir staging directory (default: <build-dir>/AppDir)
  --icon FILE           Icon file (PNG or SVG) for the AppDir
  --linuxdeploy PATH    Path to linuxdeploy (default: $LINUXDEPLOY or PATH)
  --appimagetool PATH   Path to appimagetool (default: $APPIMAGETOOL or PATH)
  --app-name NAME       Artifact name prefix (default: AssetStudio-Native)
  --version VERSION     Package version (default: parsed from CMakeLists.txt)
  -h, --help            Show this help

Environment:
  LINUXDEPLOY, APPIMAGETOOL, ARCH, OUTPUT_DIR
  APPIMAGE_EXTRACT_AND_RUN=1 may be needed for AppImage tools when FUSE is unavailable.

Examples:
  cmake --preset release && cmake --build --preset release
  packaging/linux/build-appimage.sh
  packaging/linux/build-appimage.sh --build-dir build-release
  packaging/linux/build-appimage.sh --skip-install --prefix build-release/install --icon asset.png
EOF
}

die() { echo "error: $*" >&2; exit 1; }
info() { echo "==> $*"; }
warn() { echo "warning: $*" >&2; }

build_dir="${repo_root}/build-release"
prefix=""
skip_install=0
output_dir="${OUTPUT_DIR:-${repo_root}/dist}"
appdir=""
icon=""
linuxdeploy="${LINUXDEPLOY:-}"
appimagetool="${APPIMAGETOOL:-}"
app_name="AssetStudio-Native"
version=""

while [[ $# -gt 0 ]]; do
    case "$1" in
        --build-dir)
            [[ $# -ge 2 ]] || die "--build-dir requires a value"
            build_dir="$2"; shift 2 ;;
        --prefix)
            [[ $# -ge 2 ]] || die "--prefix requires a value"
            prefix="$2"; shift 2 ;;
        --skip-install)
            skip_install=1; shift ;;
        --output)
            [[ $# -ge 2 ]] || die "--output requires a value"
            output_dir="$2"; shift 2 ;;
        --appdir)
            [[ $# -ge 2 ]] || die "--appdir requires a value"
            appdir="$2"; shift 2 ;;
        --icon)
            [[ $# -ge 2 ]] || die "--icon requires a value"
            icon="$2"; shift 2 ;;
        --linuxdeploy)
            [[ $# -ge 2 ]] || die "--linuxdeploy requires a value"
            linuxdeploy="$2"; shift 2 ;;
        --appimagetool)
            [[ $# -ge 2 ]] || die "--appimagetool requires a value"
            appimagetool="$2"; shift 2 ;;
        --app-name)
            [[ $# -ge 2 ]] || die "--app-name requires a value"
            app_name="$2"; shift 2 ;;
        --version)
            [[ $# -ge 2 ]] || die "--version requires a value"
            version="$2"; shift 2 ;;
        -h|--help)
            usage; exit 0 ;;
        *)
            die "unknown option: $1 (use --help)" ;;
    esac
done

if [[ -z "$prefix" ]]; then
    prefix="${build_dir}/install"
fi
if [[ -z "$appdir" ]]; then
    appdir="${build_dir}/AppDir"
fi

if [[ -z "$version" ]]; then
    version="$(sed -n 's/^[[:space:]]*project([^)]*VERSION[[:space:]]\+\([^[:space:])]\+\).*/\1/p' \
        "${repo_root}/CMakeLists.txt" | head -n 1 || true)"
    [[ -n "$version" ]] || version="0.1.0"
fi

arch="${ARCH:-$(uname -m)}"
case "$arch" in
    amd64|x86_64) arch="x86_64" ;;
    arm64|aarch64) arch="aarch64" ;;
    *) die "unsupported architecture: $arch (set ARCH=x86_64 or ARCH=aarch64)" ;;
esac
export ARCH="$arch"

if [[ "$skip_install" -eq 0 ]]; then
    command -v cmake >/dev/null 2>&1 || die "cmake not found in PATH"
    [[ -f "${build_dir}/CMakeCache.txt" ]] || die \
        "CMake build directory is not configured: ${build_dir}
Configure and build first, for example:
  cmake --preset release
  cmake --build --preset release"
    info "Installing build from ${build_dir} into ${prefix}"
    cmake --install "${build_dir}" --prefix "${prefix}"
fi

[[ -d "$prefix" ]] || die "install prefix does not exist: ${prefix}"
[[ -d "${prefix}/bin" ]] || die "install prefix has no bin/ directory: ${prefix}"

exe=""
for candidate in assetstudio-gui assetstudio-native-gui assetstudio; do
    if [[ -x "${prefix}/bin/${candidate}" ]]; then
        exe="$candidate"
        break
    fi
done
if [[ -z "$exe" ]]; then
    die "no assetstudio executable found in ${prefix}/bin (expected assetstudio-gui or assetstudio)"
fi
if [[ -x "${prefix}/bin/assetstudio-gui" ]]; then
    exe="assetstudio-gui"
fi

if [[ -z "$icon" ]]; then
    icon="$(find "${prefix}/share/icons" -type f \
        \( -name 'assetstudio.png' -o -name 'assetstudio.svg' \) \
        2>/dev/null | head -n 1 || true)"
fi
if [[ -z "$icon" ]]; then
    for candidate in \
        "${script_dir}/assetstudio.png" \
        "${script_dir}/assetstudio.svg"; do
        if [[ -f "$candidate" ]]; then
            icon="$candidate"
            break
        fi
    done
fi
[[ -n "$icon" ]] || die \
    "no application icon found; pass --icon FILE (PNG or SVG) or install share/icons/.../assetstudio.png"
[[ -f "$icon" ]] || die "icon file not found: ${icon}"

icon_ext=""
case "$icon" in
    *.png) icon_ext="png" ;;
    *.svg) icon_ext="svg" ;;
    *) die "icon must be a .png or .svg file: ${icon}" ;;
esac
icon_name="assetstudio.${icon_ext}"

case "$appdir" in
    ""|"/")
        die "refusing to use unsafe AppDir path: '${appdir}'" ;;
esac

info "Staging AppDir at ${appdir}"
rm -rf -- "${appdir}"
mkdir -p "${appdir}/usr" "${appdir}/usr/share/applications"
cp -a "${prefix}/." "${appdir}/usr/"

install -m 0644 "${script_dir}/assetstudio.desktop" \
    "${appdir}/usr/share/applications/assetstudio.desktop"
install -m 0644 "${script_dir}/assetstudio.desktop" \
    "${appdir}/assetstudio.desktop"

if [[ "$exe" != "assetstudio-gui" ]]; then
    warn "assetstudio-gui not found; desktop entry will launch '${exe}'"
    sed -i \
        -e "s|^Exec=assetstudio-gui|Exec=${exe}|" \
        -e "s|^TryExec=assetstudio-gui|TryExec=${exe}|" \
        "${appdir}/assetstudio.desktop" \
        "${appdir}/usr/share/applications/assetstudio.desktop"
fi

install -m 0644 "$icon" "${appdir}/${icon_name}"
if [[ "$icon_ext" == "svg" ]]; then
    install -d "${appdir}/usr/share/icons/hicolor/scalable/apps"
    install -m 0644 "$icon" \
        "${appdir}/usr/share/icons/hicolor/scalable/apps/assetstudio.svg"
else
    install -d "${appdir}/usr/share/icons/hicolor/256x256/apps"
    install -m 0644 "$icon" \
        "${appdir}/usr/share/icons/hicolor/256x256/apps/assetstudio.png"
fi

cat > "${appdir}/AppRun" <<EOF
#!/bin/sh
set -eu
HERE="\$(dirname "\$(readlink -f "\$0")")"
export PATH="\$HERE/usr/bin:\${PATH:-}"
if [ -d "\$HERE/usr/lib" ]; then
    export LD_LIBRARY_PATH="\$HERE/usr/lib:\$HERE/usr/lib/x86_64-linux-gnu:\$HERE/usr/lib/aarch64-linux-gnu:\${LD_LIBRARY_PATH:-}"
fi
exec "\$HERE/usr/bin/${exe}" "\$@"
EOF
chmod 0755 "${appdir}/AppRun"

if [[ -z "$linuxdeploy" ]] && command -v linuxdeploy >/dev/null 2>&1; then
    linuxdeploy="$(command -v linuxdeploy)"
fi
if [[ -n "$linuxdeploy" ]]; then
    [[ -x "$linuxdeploy" ]] || die "linuxdeploy is not executable: ${linuxdeploy}"
    info "Collecting runtime libraries with linuxdeploy: ${linuxdeploy}"
    "$linuxdeploy" \
        --appdir "${appdir}" \
        --executable "${appdir}/usr/bin/${exe}" \
        --desktop-file "${appdir}/assetstudio.desktop" \
        --icon-file "${appdir}/${icon_name}"
else
    warn "linuxdeploy not found; runtime shared libraries were not bundled (set LINUXDEPLOY or --linuxdeploy)."
fi

if [[ -z "$appimagetool" ]] && command -v appimagetool >/dev/null 2>&1; then
    appimagetool="$(command -v appimagetool)"
fi
if [[ -z "$appimagetool" ]]; then
    warn "appimagetool not found; AppDir is ready at ${appdir} but no AppImage was produced."
    echo "Install appimagetool or pass --appimagetool PATH (or set APPIMAGETOOL)."
    exit 0
fi
[[ -x "$appimagetool" ]] || die "appimagetool is not executable: ${appimagetool}"

mkdir -p "$output_dir"
output_file="${output_dir}/${app_name}-${version}-${arch}.AppImage"
rm -f -- "$output_file"

info "Creating AppImage: ${output_file}"
ARCH="$arch" "$appimagetool" "${appdir}" "${output_file}"
[[ -s "$output_file" ]] || die "appimagetool did not produce the expected file: ${output_file}"
chmod 0755 "$output_file"
info "AppImage written to ${output_file}"
