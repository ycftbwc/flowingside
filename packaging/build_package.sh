#!/bin/sh
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
LICENSE_FILE="$REPO_ROOT/LICENSE"

abs_path() {
    case "$1" in
        /*) printf '%s\n' "$1" ;;
        *) printf '%s/%s\n' "$(pwd)" "$1" ;;
    esac
}

ensure_parent() {
    mkdir -p "$(dirname -- "$1")"
}

cmd="${1:-}"
[ -n "$cmd" ] || { echo "Usage: $0 <deb|rpm-fedora|rpm-opensuse|arch|freebsd-pkg> ..." >&2; exit 1; }
shift

case "$cmd" in
    deb)
        bin_path=$(abs_path "$1")
        version="$2"
        arch="$3"
        out_deb=$(abs_path "$4")
        ensure_parent "$out_deb"

        work=$(mktemp -d "${TMPDIR:-/tmp}/fs-deb.XXXXXX")
        trap 'rm -rf "$work"' EXIT
        stage="$work/stage"
        mkdir -p "$stage/DEBIAN" "$stage/usr/bin" "$stage/usr/share/doc/flowingside"
        install -m 0755 "$bin_path" "$stage/usr/bin/flowingside"
        install -m 0644 "$LICENSE_FILE" "$stage/usr/share/doc/flowingside/copyright"

        cat > "$stage/DEBIAN/control" <<EOF
Package: flowingside
Version: ${version}
Section: net
Priority: optional
Architecture: ${arch}
Maintainer: azerty-xmpp <azerty-xmpp@users.noreply.github.com>
Depends: libtorrent-rasterbar2.0t64, libcurl4t64, libssh2-1t64, libsqlite3-0, liburing2, libpugixml1v5, libssl3t64, zlib1g, libzstd1
Recommends: ffmpeg
Suggests: yt-dlp
Homepage: https://github.com/ycftbwc/flowingside
Description: Fast CLI download manager for links, torrents, Soulseek, SFTP, and streams
 flowingside downloads HTTP/HTTPS/FTP/SFTP files, BitTorrent (v1/v2/hybrid)
 torrents and magnets, Soulseek P2P files/albums, and HLS/DASH streams in a
 detached background daemon with SQLite caching, selective file filtering,
 yt-dlp fallback, and Transmission/aria2 remote RPC compatibility.
EOF

        dpkg-deb --root-owner-group --build "$stage" "$out_deb"
        dpkg-deb --info "$out_deb"
        dpkg-deb --contents "$out_deb"
        ;;

    rpm-fedora|rpm-opensuse)
        bin_path=$(abs_path "$1")
        version="$2"
        out_rpm=$(abs_path "$3")
        ensure_parent "$out_rpm"

        if [ "$cmd" = "rpm-fedora" ]; then
            reqs="rb_libtorrent, libcurl, libssh2, sqlite-libs, liburing, pugixml, openssl-libs, zlib-ng-compat, libzstd"
            recs="ffmpeg-free"
        else
            reqs="libtorrent-rasterbar2_1, libcurl4, libssh2-1, libsqlite3-0, liburing2, libpugixml1, libopenssl3, libz1, libzstd1"
            recs="ffmpeg"
        fi

        work=$(mktemp -d "${TMPDIR:-/tmp}/fs-rpm.XXXXXX")
        trap 'rm -rf "$work"' EXIT
        top="$work/rpmbuild"
        mkdir -p "$top/BUILD" "$top/RPMS" "$top/SOURCES" "$top/SPECS" "$top/SRPMS"
        cp "$bin_path" "$top/SOURCES/flowingside"
        cp "$LICENSE_FILE" "$top/SOURCES/LICENSE"

        spec="$top/SPECS/flowingside.spec"
        cat > "$spec" <<EOF
%global debug_package %{nil}
AutoReqProv: no

Name:           flowingside
Version:        ${version}
Release:        1
Summary:        Fast, zero-hassle CLI download manager for links, torrents, Soulseek, SFTP, and streams
License:        MIT
URL:            https://github.com/ycftbwc/flowingside
Requires:       ${reqs}
Recommends:     ${recs}
Suggests:       yt-dlp

%description
flowingside downloads HTTP/HTTPS/FTP/SFTP files, BitTorrent (v1/v2/hybrid)
torrents and magnets, Soulseek P2P files/albums, and HLS/DASH streams in a
detached background daemon with SQLite caching, selective file filtering,
yt-dlp fallback, and Transmission/aria2 remote RPC compatibility.

%install
mkdir -p %{buildroot}/usr/bin %{buildroot}/usr/share/licenses/flowingside
install -m 0755 %{_sourcedir}/flowingside %{buildroot}/usr/bin/flowingside
install -m 0644 %{_sourcedir}/LICENSE %{buildroot}/usr/share/licenses/flowingside/LICENSE

%files
/usr/bin/flowingside
%license /usr/share/licenses/flowingside/LICENSE
EOF

        rpmbuild -bb --define "_topdir $top" "$spec"
        built_rpm=$(find "$top/RPMS" -name '*.rpm' | head -n 1)
        [ -n "$built_rpm" ] || { echo "No RPM produced" >&2; exit 1; }
        cp "$built_rpm" "$out_rpm"
        rpm -qip "$out_rpm"
        rpm -qlp "$out_rpm"
        ;;

    arch)
        bin_path=$(abs_path "$1")
        version="$2"
        out_pkg=$(abs_path "$3")
        ensure_parent "$out_pkg"

        work=$(mktemp -d "${TMPDIR:-/tmp}/fs-arch.XXXXXX")
        trap 'rm -rf "$work"' EXIT
        chmod 0777 "$work"
        cp "$bin_path" "$work/flowingside-bin"
        cp "$LICENSE_FILE" "$work/LICENSE"

        cat > "$work/PKGBUILD" <<EOF
pkgname=flowingside
pkgver=${version}
pkgrel=1
pkgdesc="Fast, zero-hassle CLI download manager for links, torrents, Soulseek, SFTP, and video streams"
arch=('x86_64')
url="https://github.com/ycftbwc/flowingside"
license=('MIT')
depends=('libtorrent-rasterbar' 'curl' 'libssh2' 'sqlite' 'liburing' 'pugixml' 'openssl' 'zlib' 'zstd')
optdepends=('ffmpeg: download and remux HLS/DASH video streams'
            'yt-dlp: download from 1,000+ media sites (YouTube, Twitch, Vimeo, etc.)')
source=("flowingside-bin" "LICENSE")
sha256sums=('SKIP' 'SKIP')
options=('!strip')

package() {
  install -Dm755 "\$srcdir/flowingside-bin" "\$pkgdir/usr/bin/flowingside"
  install -Dm644 "\$srcdir/LICENSE" "\$pkgdir/usr/share/licenses/\$pkgname/LICENSE"
}
EOF
        chmod 0644 "$work/flowingside-bin" "$work/LICENSE" "$work/PKGBUILD"

        if [ "$(id -u)" -eq 0 ]; then
            id builder >/dev/null 2>&1 || useradd -m builder
            chown -R builder:builder "$work"
            su -s /bin/sh builder -c "cd '$work' && PKGDEST='$work' makepkg -f --nodeps --skipchecksums"
        else
            (cd "$work" && PKGDEST="$work" makepkg -f --nodeps --skipchecksums)
        fi

        built_pkg=$(find "$work" -maxdepth 1 -name 'flowingside-*.pkg.tar.*' | head -n 1)
        [ -n "$built_pkg" ] || { echo "No Arch package produced" >&2; exit 1; }
        cp "$built_pkg" "$out_pkg"
        pacman -Qip "$out_pkg"
        pacman -Qlp "$out_pkg"
        ;;

    freebsd-pkg)
        bin_path=$(abs_path "$1")
        version="$2"
        out_pkg=$(abs_path "$3")
        ensure_parent "$out_pkg"

        work=$(mktemp -d "${TMPDIR:-/tmp}/fs-fbsd.XXXXXX")
        trap 'rm -rf "$work"' EXIT
        stage="$work/stage"
        outdir="$work/out"
        mkdir -p "$stage/usr/local/bin" "$stage/usr/local/share/licenses/flowingside" "$outdir"
        install -m 0755 "$bin_path" "$stage/usr/local/bin/flowingside"
        install -m 0644 "$LICENSE_FILE" "$stage/usr/local/share/licenses/flowingside/LICENSE"

        abi=$(pkg config ABI)
        flatsize=$(($(wc -c < "$stage/usr/local/bin/flowingside") + $(wc -c < "$stage/usr/local/share/licenses/flowingside/LICENSE")))

        deps_json=""
        for dep in libtorrent-rasterbar2 boost-libs curl libssh2 sqlite3 pugixml zstd; do
            origin=$(pkg query '%o' "$dep")
            dver=$(pkg query '%v' "$dep")
            [ -n "$origin" ] && [ -n "$dver" ] || { echo "Missing pkg metadata for $dep" >&2; exit 1; }
            entry="    \"${dep}\": {\"origin\": \"${origin}\", \"version\": \"${dver}\"}"
            if [ -z "$deps_json" ]; then
                deps_json="$entry"
            else
                deps_json="$deps_json,
$entry"
            fi
        done

        cat > "$work/+MANIFEST" <<EOF
{
  "name": "flowingside",
  "origin": "net-p2p/flowingside",
  "version": "${version}",
  "comment": "Fast, zero-hassle CLI download manager for links, torrents, Soulseek, SFTP, and streams",
  "maintainer": "azerty-xmpp@users.noreply.github.com",
  "www": "https://github.com/ycftbwc/flowingside",
  "abi": "${abi}",
  "prefix": "/usr/local",
  "licenselogic": "single",
  "licenses": ["MIT"],
  "flatsize": ${flatsize},
  "desc": "flowingside downloads HTTP/HTTPS/FTP/SFTP files, BitTorrent (v1/v2/hybrid) torrents and magnets, Soulseek P2P files/albums, and HLS/DASH streams in a detached background daemon with SQLite caching, selective file filtering, yt-dlp fallback, and Transmission/aria2 remote RPC compatibility.",
  "deps": {
${deps_json}
  }
}
EOF
        cat > "$work/pkg-plist" <<'EOF'
bin/flowingside
share/licenses/flowingside/LICENSE
EOF

        pkg create -M "$work/+MANIFEST" -p "$work/pkg-plist" -r "$stage" -o "$outdir"
        built_pkg=$(find "$outdir" -maxdepth 1 -name 'flowingside-*.pkg' | head -n 1)
        [ -n "$built_pkg" ] || { echo "No FreeBSD package produced" >&2; exit 1; }
        cp "$built_pkg" "$out_pkg"
        pkg info -F "$out_pkg"
        pkg info -l -F "$out_pkg"
        ;;

    *)
        echo "Unknown target: $cmd" >&2
        exit 1
        ;;
esac
