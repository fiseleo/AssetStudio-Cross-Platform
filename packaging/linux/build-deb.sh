#!/usr/bin/env bash
# Build a Debian package (.deb) for AssetStudio Native.
#
# Uses CPack when the build directory has a CPackConfig.cmake (or when
# --method cpack is selected); otherwise builds a package tree from the CMake
# install prefix and invokes dpkg-deb.
set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd "${script_dir}/../.." && pwd)"

usage() {
    cat <<'EOF'
Usage: packaging/linux/build-deb.sh [options]

Options:
  --build-dir DIR       CMake build directory (default: <repo>/build-release)
  --prefix DIR          Install prefix to package (default: <build-dir>/install)
  --skip-install        Do not run `cmake --install`; reuse an existing --prefix
  --output DIR          Directory for the .deb (default: <repo>/dist)
  --method MODE         auto, cpack, or dpkg (default: auto)
  --package NAME        Debian package name (default: assetstudio-native)
  --version VERSION     Package version (default: parsed from CMakeLists.txt)
  --arch ARCH           Debian architecture (default: dpkg --print-architecture)
  --depends LIST        Comma-separated Depends for dpkg-deb mode
  --maintainer STRING   Maintainer field for dpkg-deb mode
  -h, --help            Show this help

Examples:
  cmake --preset release && cmake --build --preset release
  packaging/linux/build-deb.sh
  packaging/linux/build-deb.sh --method dpkg --output dist
  packaging/linux/build-deb.sh --skip-install --prefix build-release/install
EOF
}

die() { echo "error: $*" >&2; exit 1; }
info() { echo "==> $*"; }
warn() { echo "warning: $*" >&2; }

build_dir="${repo_root}/build-release"
prefix=""
skip_install=0
output_dir="${repo_root}/dist"
method="auto"
package_name="assetstudio-native"
version=""
arch=""
depends="libc6, libstdc++6"
maintainer="AssetStudio Native Maintainers <maintainers@assetstudio-native.invalid>"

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
        --method)
            [[ $# -ge 2 ]] || die "--method requires a value"
            method="$2"; shift 2 ;;
        --package)
            [[ $# -ge 2 ]] || die "--package requires a value"
            package_name="$2"; shift 2 ;;
        --version)
            [[ $# -ge 2 ]] || die "--version requires a value"
            version="$2"; shift 2 ;;
        --arch)
            [[ $# -ge 2 ]] || die "--arch requires a value"
            arch="$2"; shift 2 ;;
        --depends)
            [[ $# -ge 2 ]] || die "--depends requires a value"
            depends="$2"; shift 2 ;;
        --maintainer)
            [[ $# -ge 2 ]] || die "--maintainer requires a value"
            maintainer="$2"; shift 2 ;;
        -h|--help)
            usage; exit 0 ;;
        *)
            die "unknown option: $1 (use --help)" ;;
    esac
done

case "$method" in
    auto|cpack|dpkg) ;;
    *) die "--method must be one of: auto, cpack, dpkg" ;;
esac
[[ "$package_name" =~ ^[a-z0-9][a-z0-9+.-]+$ ]] || die \
    "invalid Debian package name: ${package_name} (use lowercase letters, digits, +, ., -)"

if [[ -z "$prefix" ]]; then
    prefix="${build_dir}/install"
fi
if [[ -z "$version" ]]; then
    version="$(sed -n 's/^[[:space:]]*project([^)]*VERSION[[:space:]]\+\([^[:space:])]\+\).*/\1/p' \
        "${repo_root}/CMakeLists.txt" | head -n 1 || true)"
    [[ -n "$version" ]] || version="0.1.0"
fi
if [[ -z "$arch" ]]; then
    if command -v dpkg >/dev/null 2>&1; then
        arch="$(dpkg --print-architecture)"
    else
        case "$(uname -m)" in
            x86_64|amd64) arch="amd64" ;;
            aarch64|arm64) arch="arm64" ;;
            *) arch="$(uname -m)" ;;
        esac
    fi
fi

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
if [[ ! -d "${prefix}/bin" ]] || ! find "${prefix}/bin" -maxdepth 1 -type f -perm -u+x \
    \( -name 'assetstudio*' \) -print -quit 2>/dev/null | grep -q .; then
    die "no assetstudio executable found in ${prefix}/bin"
fi

if [[ "$method" == "auto" ]]; then
    if [[ -f "${build_dir}/CPackConfig.cmake" ]]; then
        method="cpack"
    else
        method="dpkg"
    fi
fi

mkdir -p "$output_dir"

if [[ "$method" == "cpack" ]]; then
    command -v cpack >/dev/null 2>&1 || die "cpack not found in PATH (use --method dpkg to package with dpkg-deb)"
    [[ -f "${build_dir}/CPackConfig.cmake" ]] || die \
        "CPackConfig.cmake not found in ${build_dir} (enable CPack in CMake or use --method dpkg)"
    info "Building Debian package with CPack"
    cpack -G DEB --config "${build_dir}/CPackConfig.cmake" -B "${output_dir}"
    deb_file="$(ls -1t "${output_dir}"/*.deb 2>/dev/null | head -n 1 || true)"
    [[ -n "$deb_file" && -s "$deb_file" ]] || die \
        "CPack completed but no .deb file was found in ${output_dir}"
    if command -v dpkg-deb >/dev/null 2>&1; then
        dpkg-deb --info "$deb_file" >/dev/null
    fi
    info "Debian package written to ${deb_file}"
    exit 0
fi

command -v dpkg-deb >/dev/null 2>&1 || die "dpkg-deb not found in PATH (install dpkg or use --method cpack)"

pkgroot="$(mktemp -d "${TMPDIR:-/tmp}/assetstudio-deb.XXXXXX")"
cleanup() {
    if [[ -n "${pkgroot:-}" && -d "$pkgroot" ]]; then
        rm -rf -- "$pkgroot"
    fi
}
trap cleanup EXIT
chmod 0755 "$pkgroot"

info "Staging Debian package tree"
mkdir -p "${pkgroot}/DEBIAN" "${pkgroot}/usr"
if [[ -d "${prefix}/usr" && ! -d "${prefix}/bin" && ! -d "${prefix}/share" ]]; then
    cp -a "${prefix}/usr/." "${pkgroot}/usr/"
else
    cp -a "${prefix}/." "${pkgroot}/usr/"
fi

if [[ ! -f "${pkgroot}/usr/share/applications/assetstudio.desktop" ]]; then
    install -d "${pkgroot}/usr/share/applications"
    install -m 0644 "${script_dir}/assetstudio.desktop" \
        "${pkgroot}/usr/share/applications/assetstudio.desktop"
fi
if [[ -f "${repo_root}/LICENSE" ]]; then
    install -d "${pkgroot}/usr/share/doc/${package_name}"
    install -m 0644 "${repo_root}/LICENSE" \
        "${pkgroot}/usr/share/doc/${package_name}/copyright"
fi
if [[ -f "${repo_root}/docs/USER_GUIDE.md" ]]; then
    install -d "${pkgroot}/usr/share/doc/${package_name}"
    install -m 0644 "${repo_root}/docs/USER_GUIDE.md" \
        "${pkgroot}/usr/share/doc/${package_name}/USER_GUIDE.md"
fi

find "${pkgroot}/usr" -type d -exec chmod 0755 {} +
find "${pkgroot}/usr" -type f -exec chmod 0644 {} +
if [[ -d "${pkgroot}/usr/bin" ]]; then
    find "${pkgroot}/usr/bin" -type f -exec chmod 0755 {} +
fi

installed_size="$(du -sk "${pkgroot}/usr" | awk '{print $1}')"
{
    echo "Package: ${package_name}"
    echo "Version: ${version}"
    echo "Section: graphics"
    echo "Priority: optional"
    echo "Architecture: ${arch}"
    echo "Maintainer: ${maintainer}"
    echo "Installed-Size: ${installed_size}"
    if [[ -n "$depends" ]]; then
        echo "Depends: ${depends}"
    fi
    echo "Description: Native cross-platform Unity asset inspector and exporter"
    echo " AssetStudio Native is a C++23 rewrite of AssetStudio for Linux, Windows,"
    echo " and macOS. It inspects Unity AssetBundles and SerializedFile data and"
    echo " exports textures, meshes, audio, text, and raw assets."
} > "${pkgroot}/DEBIAN/control"
chmod 0755 "${pkgroot}/DEBIAN"
chmod 0644 "${pkgroot}/DEBIAN/control"

(
    cd "$pkgroot"
    find usr -type f -print0 | sort -z | xargs -0 md5sum > DEBIAN/md5sums
)
chmod 0644 "${pkgroot}/DEBIAN/md5sums"

deb_file="${output_dir}/${package_name}_${version}_${arch}.deb"
rm -f -- "$deb_file"
info "Creating Debian package: ${deb_file}"
dpkg-deb --root-owner-group --build "${pkgroot}" "${deb_file}"
dpkg-deb --info "$deb_file" >/dev/null
info "Debian package written to ${deb_file}"
