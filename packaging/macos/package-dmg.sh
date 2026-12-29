#!/usr/bin/env bash
# Stage an AssetStudio Native .app bundle and create a macOS DMG.
#
# The script can package an existing .app (--app), or stage a bundle from a CMake
# install prefix (either an installed .app or install-prefix/bin). It optionally
# runs macdeployqt and copies MoltenVK if present, then creates a DMG with hdiutil.
set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd "${script_dir}/../.." && pwd)"

usage() {
    cat <<'EOF'
Usage: packaging/macos/package-dmg.sh [options]

Options:
  --build-dir DIR       CMake build directory (default: <repo>/build-release)
  --prefix DIR          Install prefix to stage (default: <build-dir>/install)
  --skip-install        Do not run `cmake --install`; reuse an existing --prefix
  --output DIR          Directory for the DMG (default: <repo>/dist)
  --app PATH            Existing .app bundle to stage/package instead of installing
  --app-name NAME       Bundle name without .app (default: AssetStudio Native)
  --executable NAME     Executable name inside <prefix>/bin (default: assetstudio-gui)
  --icon FILE           Optional .icns icon for the app bundle
  --version VERSION     Package version (default: parsed from CMakeLists.txt)
  --bundle-id ID        CFBundleIdentifier (default: com.assetstudio.native)
  --volume-name NAME    DMG volume name (default: AssetStudio Native)
  --min-macos VERSION   Minimum macOS version (default: 12.0 or MACOSX_DEPLOYMENT_TARGET)
  --skip-deploy         Do not run macdeployqt even if Qt is linked
  -h, --help            Show this help

Notes:
  - hdiutil is only available on macOS; this script must run on macOS.
  - Vulkan previews require MoltenVK (libMoltenVK.dylib + MoltenVK_icd.json).
    If MoltenVK is found under --prefix/lib, $MOLTENVK_DIR, /opt/homebrew, or
    /usr/local, it is copied into the staged bundle; otherwise a note is printed.
  - Set QT_BIN_DIR or put macdeployqt on PATH when packaging a Qt-linked GUI.
EOF
}

die() { echo "error: $*" >&2; exit 1; }
info() { echo "==> $*"; }
warn() { echo "warning: $*" >&2; }

escape_sed() {
    printf '%s' "$1" | sed -e 's/[\\&|]/\\&/g'
}

build_dir="${repo_root}/build-release"
prefix=""
skip_install=0
output_dir="${OUTPUT_DIR:-${repo_root}/dist}"
existing_app=""
app_name="AssetStudio Native"
executable_arg=""
icon=""
version=""
bundle_id="com.assetstudio.native"
volume_name="AssetStudio Native"
min_macos="${MACOSX_DEPLOYMENT_TARGET:-12.0}"
skip_deploy=0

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
        --app)
            [[ $# -ge 2 ]] || die "--app requires a value"
            existing_app="$2"; shift 2 ;;
        --app-name)
            [[ $# -ge 2 ]] || die "--app-name requires a value"
            app_name="$2"; shift 2 ;;
        --executable)
            [[ $# -ge 2 ]] || die "--executable requires a value"
            executable_arg="$2"; shift 2 ;;
        --icon)
            [[ $# -ge 2 ]] || die "--icon requires a value"
            icon="$2"; shift 2 ;;
        --version)
            [[ $# -ge 2 ]] || die "--version requires a value"
            version="$2"; shift 2 ;;
        --bundle-id)
            [[ $# -ge 2 ]] || die "--bundle-id requires a value"
            bundle_id="$2"; shift 2 ;;
        --volume-name)
            [[ $# -ge 2 ]] || die "--volume-name requires a value"
            volume_name="$2"; shift 2 ;;
        --min-macos)
            [[ $# -ge 2 ]] || die "--min-macos requires a value"
            min_macos="$2"; shift 2 ;;
        --skip-deploy)
            skip_deploy=1; shift ;;
        -h|--help)
            usage; exit 0 ;;
        *)
            die "unknown option: $1 (use --help)" ;;
    esac
done

[[ "$(uname -s)" == "Darwin" ]] || die "package-dmg.sh requires macOS (hdiutil is only available on macOS)"
command -v hdiutil >/dev/null 2>&1 || die "hdiutil not found in PATH"
command -v ditto >/dev/null 2>&1 || die "ditto not found in PATH"

case "$app_name" in
    *.app) die "--app-name must not include the .app suffix: ${app_name}" ;;
esac
case "$app_name" in
    ""|*/*) die "invalid --app-name: '${app_name}'" ;;
esac

if [[ -z "$prefix" ]]; then
    prefix="${build_dir}/install"
fi
if [[ -z "$version" ]]; then
    version="$(sed -n 's/^[[:space:]]*project([^)]*VERSION[[:space:]]\+\([^[:space:])]\+\).*/\1/p' \
        "${repo_root}/CMakeLists.txt" | head -n 1 || true)"
    [[ -n "$version" ]] || version="0.1.0"
fi

if [[ -n "$icon" ]]; then
    [[ -f "$icon" ]] || die "icon file not found: ${icon}"
    case "$icon" in
        *.icns) ;;
        *) die "--icon must be a .icns file: ${icon}" ;;
    esac
fi

source_app=""
if [[ -n "$existing_app" ]]; then
    [[ -d "$existing_app" ]] || die "--app does not exist: ${existing_app}"
    case "$existing_app" in
        *.app) ;;
        *) die "--app must point to a .app bundle: ${existing_app}" ;;
    esac
    source_app="$existing_app"
fi

if [[ -z "$source_app" ]]; then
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
    source_app="$(find "$prefix" -maxdepth 4 -type d -name '*.app' 2>/dev/null | head -n 1 || true)"
fi

stage_root="${build_dir}/package-stage"
mkdir -p "$stage_root"
app_path="${stage_root}/${app_name}.app"
case "$app_path" in
    ""|"/")
        die "refusing to use unsafe app staging path: '${app_path}'" ;;
esac
if [[ -d "$app_path" ]]; then
    rm -rf -- "$app_path"
fi

if [[ -n "$source_app" ]]; then
    info "Staging existing app bundle ${source_app} into ${app_path}"
    ditto "$source_app" "$app_path"
else
    info "Staging ${app_name}.app from ${prefix}"
    if [[ -n "$executable_arg" ]]; then
        exe_path="${prefix}/bin/${executable_arg}"
        if [[ ! -f "$exe_path" ]]; then
            exe_path="$(find "$prefix" -maxdepth 4 -type f -name "$executable_arg" 2>/dev/null | head -n 1 || true)"
        fi
        [[ -n "$exe_path" && -f "$exe_path" && -x "$exe_path" ]] || die \
            "executable not found in install prefix: ${executable_arg}"
        executable_name="$(basename "$exe_path")"
    else
        exe_path=""
        for candidate in assetstudio-gui assetstudio-native-gui assetstudio; do
            if [[ -f "${prefix}/bin/${candidate}" ]]; then
                exe_path="${prefix}/bin/${candidate}"
                executable_name="$candidate"
                break
            fi
        done
        if [[ -z "$exe_path" ]]; then
            for candidate in assetstudio-gui assetstudio-native-gui assetstudio; do
                candidate_path="$(find "$prefix" -maxdepth 4 -type f -name "$candidate" 2>/dev/null | head -n 1 || true)"
                if [[ -n "$candidate_path" && -x "$candidate_path" ]]; then
                    exe_path="$candidate_path"
                    executable_name="$candidate"
                    break
                fi
            done
            [[ -n "$exe_path" ]] || die \
                "no assetstudio executable found in install prefix: ${prefix}"
        fi
    fi

    contents="${app_path}/Contents"
    mkdir -p "${contents}/MacOS" "${contents}/Resources" "${contents}/Frameworks"
    cp "$exe_path" "${contents}/MacOS/${executable_name}"
    chmod 0755 "${contents}/MacOS/${executable_name}"

    if [[ -d "${prefix}/lib" ]]; then
        shopt -s nullglob
        for lib in "${prefix}"/lib/*.dylib; do
            cp -f "$lib" "${contents}/Frameworks/"
        done
        shopt -u nullglob
    fi

    if [[ -d "${prefix}/share/assetstudio" ]]; then
        cp -R "${prefix}/share/assetstudio/." "${contents}/Resources/"
    fi
    if [[ -d "${repo_root}/resources/i18n" && ! -d "${contents}/Resources/i18n" ]]; then
        cp -R "${repo_root}/resources/i18n" "${contents}/Resources/i18n"
    fi
    if [[ -f "${repo_root}/LICENSE" ]]; then
        cp "${repo_root}/LICENSE" "${contents}/Resources/LICENSE"
    fi

    template="${script_dir}/Info.plist.in"
    [[ -f "$template" ]] || die "Info.plist template not found: ${template}"
    project_name="AssetStudioNative"
    copyright="Copyright (c) AssetStudio Native contributors"
    sed \
        -e "s|@PROJECT_NAME@|$(escape_sed "$project_name")|g" \
        -e "s|@PROJECT_VERSION@|$(escape_sed "$version")|g" \
        -e "s|@ASSETSTUDIO_EXECUTABLE_NAME@|$(escape_sed "$executable_name")|g" \
        -e "s|@ASSETSTUDIO_BUNDLE_IDENTIFIER@|$(escape_sed "$bundle_id")|g" \
        -e "s|@ASSETSTUDIO_MIN_SYSTEM_VERSION@|$(escape_sed "$min_macos")|g" \
        -e "s|@ASSETSTUDIO_COPYRIGHT@|$(escape_sed "$copyright")|g" \
        "$template" > "${contents}/Info.plist"
fi

contents="${app_path}/Contents"
plist="${contents}/Info.plist"
[[ -f "$plist" ]] || die "app bundle is missing Info.plist: ${plist}"
mkdir -p "${contents}/MacOS" "${contents}/Resources" "${contents}/Frameworks"

if command -v plutil >/dev/null 2>&1; then
    plutil -lint "$plist" >/dev/null || die "invalid Info.plist: ${plist}"
fi

executable_name=""
if [[ -x "/usr/libexec/PlistBuddy" ]]; then
    bundle_exec="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$plist" 2>/dev/null || true)"
    if [[ -n "$bundle_exec" && -f "${contents}/MacOS/${bundle_exec}" ]]; then
        executable_name="$bundle_exec"
    fi
fi
if [[ -z "$executable_name" ]]; then
    for candidate_file in "${contents}/MacOS"/*; do
        if [[ -f "$candidate_file" && -x "$candidate_file" ]]; then
            executable_name="$(basename "$candidate_file")"
            break
        fi
    done
fi
[[ -n "$executable_name" && -f "${contents}/MacOS/${executable_name}" ]] || die \
    "no executable found in ${contents}/MacOS"
exe_path="${contents}/MacOS/${executable_name}"

if [[ -n "$icon" ]]; then
    cp "$icon" "${contents}/Resources/assetstudio.icns"
    if [[ -x "/usr/libexec/PlistBuddy" ]]; then
        /usr/libexec/PlistBuddy -c "Add :CFBundleIconFile string assetstudio" "$plist" >/dev/null 2>&1 || \
        /usr/libexec/PlistBuddy -c "Set :CFBundleIconFile assetstudio" "$plist" >/dev/null
    fi
fi

uses_qt=0
if command -v otool >/dev/null 2>&1; then
    if otool -L "$exe_path" 2>/dev/null | grep -q 'QtCore'; then
        uses_qt=1
    fi
fi
if [[ "$uses_qt" -eq 0 && -f "${build_dir}/CMakeCache.txt" && "$executable_name" == *gui* ]]; then
    if grep -q '^Qt6[A-Za-z0-9_]*_DIR:' "${build_dir}/CMakeCache.txt" 2>/dev/null; then
        uses_qt=1
    fi
fi

if [[ "$uses_qt" -eq 1 && "$skip_deploy" -eq 0 ]]; then
    macdeployqt_bin=""
    if command -v macdeployqt >/dev/null 2>&1; then
        macdeployqt_bin="$(command -v macdeployqt)"
    elif [[ -n "${QT_BIN_DIR:-}" && -x "${QT_BIN_DIR}/macdeployqt" ]]; then
        macdeployqt_bin="${QT_BIN_DIR}/macdeployqt"
    elif [[ -x "/opt/homebrew/opt/qt/bin/macdeployqt" ]]; then
        macdeployqt_bin="/opt/homebrew/opt/qt/bin/macdeployqt"
    elif [[ -x "/opt/homebrew/bin/macdeployqt" ]]; then
        macdeployqt_bin="/opt/homebrew/bin/macdeployqt"
    elif [[ -x "/usr/local/opt/qt/bin/macdeployqt" ]]; then
        macdeployqt_bin="/usr/local/opt/qt/bin/macdeployqt"
    fi
    if [[ -n "$macdeployqt_bin" ]]; then
        info "Deploying Qt frameworks with ${macdeployqt_bin}"
        "$macdeployqt_bin" "$app_path" || die "macdeployqt failed for ${app_path}"
    else
        warn "Qt-linked executable detected but macdeployqt was not found; Qt frameworks were not bundled."
        warn "Install Qt 6 or set QT_BIN_DIR/Qt bin on PATH, then rerun without --skip-deploy."
    fi
elif [[ "$uses_qt" -eq 1 ]]; then
    info "Skipping macdeployqt at user request"
else
    info "No Qt-linked executable detected; skipping macdeployqt"
fi

moltenvk_dylib=""
for candidate in \
    "${MOLTENVK_DIR:-}/lib/libMoltenVK.dylib" \
    "${prefix}/lib/libMoltenVK.dylib" \
    "/opt/homebrew/lib/libMoltenVK.dylib" \
    "/usr/local/lib/libMoltenVK.dylib"; do
    if [[ -f "$candidate" ]]; then
        moltenvk_dylib="$candidate"
        break
    fi
done
if [[ -n "$moltenvk_dylib" ]]; then
    cp -f "$moltenvk_dylib" "${contents}/Frameworks/libMoltenVK.dylib"
    moltenvk_icd=""
    for candidate in \
        "${MOLTENVK_DIR:-}/share/vulkan/icd.d/MoltenVK_icd.json" \
        "$(dirname "$(dirname "$moltenvk_dylib")")/share/vulkan/icd.d/MoltenVK_icd.json" \
        "/opt/homebrew/share/vulkan/icd.d/MoltenVK_icd.json" \
        "/usr/local/share/vulkan/icd.d/MoltenVK_icd.json"; do
        if [[ -f "$candidate" ]]; then
            moltenvk_icd="$candidate"
            break
        fi
    done
    if [[ -n "$moltenvk_icd" ]]; then
        cp -f "$moltenvk_icd" "${contents}/Resources/MoltenVK_icd.json"
    fi
    info "Bundled MoltenVK from ${moltenvk_dylib}"
else
    warn "MoltenVK not found; Vulkan preview on macOS requires libMoltenVK.dylib in Contents/Frameworks"
    warn "and MoltenVK_icd.json in Contents/Resources (for example: brew install molten-vk). CLI parsing/export works without Vulkan."
fi

dmg_root="$(mktemp -d "${TMPDIR:-/tmp}/assetstudio-dmg.XXXXXX")"
cleanup() {
    if [[ -n "${dmg_root:-}" && -d "$dmg_root" ]]; then
        rm -rf -- "$dmg_root"
    fi
}
trap cleanup EXIT

ditto "$app_path" "${dmg_root}/${app_name}.app"
ln -s /Applications "${dmg_root}/Applications"

mkdir -p "$output_dir"
arch="$(uname -m)"
dmg_file="${output_dir}/AssetStudio-Native-${version}-${arch}.dmg"
if [[ -f "$dmg_file" ]]; then
    rm -f -- "$dmg_file"
fi

info "Creating DMG: ${dmg_file}"
hdiutil create \
    -volname "$volume_name" \
    -srcfolder "$dmg_root" \
    -ov \
    -format UDZO \
    "$dmg_file"
[[ -s "$dmg_file" ]] || die "hdiutil did not produce the expected DMG: ${dmg_file}"
hdiutil verify "$dmg_file" >/dev/null || die "DMG verification failed: ${dmg_file}"
info "DMG written to ${dmg_file}"
