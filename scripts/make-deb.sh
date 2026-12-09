#!/bin/sh
# Build a Debian binary package (hurd-amd64) for overlayfs.
#
# The Hurd image in hurd-1 is hurd-amd64, and the translator is installed
# as /hurd/overlayfs, the path the README tells users to copy it to.
# There is no Depends: generator on the host that understands a
# GNU/Hurd ELF (dpkg-shlibdeps and `file`/`ldd` here are Linux tools),
# so the dynamic binary's libraries are named by hand: everything
# except libc, libpthread and libmachuser is a Hurd library in
# hurd-libs0.3 (libnetfs, libfshelp, libiohelp, libports, libihash,
# libshouldbeinlibc, libhurduser), and the other three are in libc0.3.
# The static binary needs neither, which is why the .deb ships the
# dynamic one and leaves overlayfs.static as a fallback for a bare
# copy (see README).
#
# The Makefile's `deb` target delegates here.  Everything below is
# overridable from the environment (and thus from `make deb VAR=...`):
#
#   PKG_NAME       overlayfs
#   PKG_VERSION    0.1
#   PKG_RELEASE    1
#   PKG_ARCH       hurd-amd64
#   PKG_MAINTAINER git user.name <git user.email>
#   PKG_SECTION    utils
#   DEB_FILE       <name>_<effective-version>-<release>_<arch>.deb
#   DEB_STAGE      .deb-stage
#   DPKG_DEB       dpkg-deb
#   STRIP          $HURD_PREFIX/bin/x86_64-gnu-strip
#   CROSS_READELF  $HURD_PREFIX/bin/x86_64-gnu-readelf
#   HURD_PREFIX    $HOME/opt/x86_64-gnu
#
# PKG_VERSION_OVERRIDE=1 suppresses the dirty-tree version suffix.
#
# The output filename always matches the Version: written into the
# control file, suffix included, so `overlayfs_0.1-1_hurd-amd64.deb`
# from a dirty tree is really `0.1+git<date>.<commit>-1` inside.
# Pass DEB_FILE= explicitly to choose the name yourself.

set -eu

# Resolve the repo root from this script's location, so the script
# works from any cwd and from `make` alike.
script_dir=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
root_dir=$(dirname -- "$script_dir")
cd "$root_dir"

HURD_PREFIX=${HURD_PREFIX:-$HOME/opt/x86_64-gnu}
PKG_NAME=${PKG_NAME:-overlayfs}
PKG_VERSION=${PKG_VERSION:-0.1}
PKG_RELEASE=${PKG_RELEASE:-1}
PKG_ARCH=${PKG_ARCH:-hurd-amd64}
PKG_SECTION=${PKG_SECTION:-utils}
DEB_STAGE=${DEB_STAGE:-.deb-stage}
DPKG_DEB=${DPKG_DEB:-dpkg-deb}
STRIP=${STRIP:-$HURD_PREFIX/bin/x86_64-gnu-strip}
CROSS_READELF=${CROSS_READELF:-$HURD_PREFIX/bin/x86_64-gnu-readelf}

# Strip must use the cross strip if a bare name was given: this host's
# strip does not understand a GNU/Hurd ELF.  Prefer the triple-prefixed
# name, falling back to the bare one under the prefix.
case $STRIP in
	*/*) ;;
	*)
		if [ -x "$HURD_PREFIX/bin/x86_64-gnu-$STRIP" ]; then
			STRIP=$HURD_PREFIX/bin/x86_64-gnu-$STRIP
		elif [ -x "$HURD_PREFIX/bin/$STRIP" ]; then
			STRIP=$HURD_PREFIX/bin/$STRIP
		fi
		;;
esac

if [ -z "${PKG_MAINTAINER:-}" ]; then
	maint_name=$(git config user.name 2>/dev/null || true)
	maint_email=$(git config user.email 2>/dev/null || true)
	if [ -z "$maint_name" ] || [ -z "$maint_email" ]; then
		echo "deb: no maintainer identity; set PKG_MAINTAINER or git user.name/user.email" >&2
		exit 1
	fi
	PKG_MAINTAINER="$maint_name <$maint_email>"
elif [ "$PKG_MAINTAINER" = "<>" ]; then
	echo "deb: no maintainer identity; set PKG_MAINTAINER or git user.name/user.email" >&2
	exit 1
fi

# Guard: the packaged binary must be the Hurd ELF we built, not a host
# binary that happened to be there.
file overlayfs | grep -q 'for GNU/Hurd' \
	|| { echo "deb: overlayfs is not a GNU/Hurd ELF" >&2; exit 1; }
"$CROSS_READELF" -d overlayfs | grep -q 'libmachuser\.so\.1' \
	|| { echo "deb: overlayfs is not the dynamic translator" >&2; exit 1; }

# The git-derived version is the upstream version when the tree is
# clean, with a date-and-commit suffix when it is not, so a package
# from a dirty tree can never be mistaken for a release build.
# Release builds therefore need a clean tree (or PKG_VERSION/PKG_VERSION_OVERRIDE).
ver=$PKG_VERSION
if [ -n "$(git status --porcelain 2>/dev/null)" ] \
	&& [ -z "${PKG_VERSION_OVERRIDE:-}" ]; then
	ver="$ver+git$(date +%Y%m%d).$(git rev-parse --short HEAD 2>/dev/null || echo unknown)"
fi

DEB_FILE=${DEB_FILE:-${PKG_NAME}_${ver}-${PKG_RELEASE}_${PKG_ARCH}.deb}

echo "deb: building $PKG_NAME $ver-$PKG_RELEASE ($PKG_ARCH)"
# Clean the staging tree even when a step below fails, so a failed
# build never leaves a half-staged package behind.  Each run stages
# in its own mktemp tree under the default name, so concurrent
# builds cannot delete each other's staging mid-flight; an explicit
# DEB_STAGE= is honoured as-is.
if [ "${DEB_STAGE:-}" = ".deb-stage" ]; then
	DEB_STAGE=$(mktemp -d .deb-stage.XXXXXX)
fi
trap 'rm -rf "$DEB_STAGE"' EXIT INT TERM
rm -rf "$DEB_STAGE"
mkdir -p "$DEB_STAGE/DEBIAN" "$DEB_STAGE/hurd" \
	"$DEB_STAGE/usr/share/doc/$PKG_NAME"
install -m 0755 overlayfs "$DEB_STAGE/hurd/$PKG_NAME"
"$STRIP" --strip-debug --strip-unneeded "$DEB_STAGE/hurd/$PKG_NAME"
cp README.md "$DEB_STAGE/usr/share/doc/$PKG_NAME/README.md"
gzip -9fn "$DEB_STAGE/usr/share/doc/$PKG_NAME/README.md"
{
	echo "Format: https://www.debian.org/doc/packaging-manuals/copyright-format/1.0/"
	echo "Upstream-Name: $PKG_NAME"
	echo "Source: https://www.gnu.org/software/hurd/"
	echo
	echo "Files:"
	echo " *"
	echo "Copyright: 2026 Free Software Foundation, Inc."
	echo "License: GPL-2+"
	echo
} > "$DEB_STAGE/usr/share/doc/$PKG_NAME/copyright"
cat LICENSE >> "$DEB_STAGE/usr/share/doc/$PKG_NAME/copyright"
{
	echo "Package: $PKG_NAME"
	echo "Version: $ver-$PKG_RELEASE"
	echo "Architecture: $PKG_ARCH"
	echo "Maintainer: $PKG_MAINTAINER"
	echo "Installed-Size: $(du -sk --exclude=DEBIAN "$DEB_STAGE" | cut -f1)"
	echo "Section: $PKG_SECTION"
	echo "Priority: optional"
	echo "Depends: hurd-libs0.3, libc0.3"
	echo "Description: overlayfs translator for GNU/Hurd"
	echo " Shows several directories as one tree, with the behaviour"
	echo " of the Linux overlayfs driver: one writable upper directory"
	echo " on top of read-only lower directories."
} > "$DEB_STAGE/DEBIAN/control"
"$DPKG_DEB" --build --root-owner-group "$DEB_STAGE" "$DEB_FILE"
sha256sum "$DEB_FILE"
