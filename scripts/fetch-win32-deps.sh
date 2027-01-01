#!/usr/bin/env bash
#
# Download and extract the 32-bit Windows build inputs for the OpenVK
# plugin, verifying every archive against a pinned SHA-256 and every
# extracted component against the files the Windows build actually uses.
#
# The files are kept outside the repository in .deps/win32 by default.
# Set OPENVK_WIN_DEPS to use a different directory.
#
# Layout below OPENVK_WIN_DEPS:
#   downloads/<archive>.part   in-progress downloads (also checksum-verified
#                              before they are published)
#   downloads/<archive>       verified archives
#   prefix/.staging/<...>      temporary extraction trees, published only
#                              after their contents pass the checks
#   prefix/<component>         published (ready) components
#   prefix/<component>.broken-<timestamp>
#                              previous damaged copies, kept aside so this
#                              script never deletes anything behind your back
#
# Re-running is safe: complete components and matching archives are left
# alone, only damaged or missing pieces are restored.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEPS="${OPENVK_WIN_DEPS:-$ROOT/.deps/win32}"
DOWNLOADS="$DEPS/downloads"
PREFIX="$DEPS/prefix"
STAGING="$PREFIX/.staging"

# ---------------------------------------------------------------- versions
# Do not upgrade the toolchain here: these inputs are matched to the
# Pidgin 2.14.14 / GLib 2.28.8 target of the Windows 7 build.

PIDGIN_VERSION="2.14.14"
GTK_BUNDLE="gtk+-bundle_2.24.10-20120208_win32.zip"

PIDGIN_ZIP="$DOWNLOADS/pidgin-$PIDGIN_VERSION-win32-bin.zip"
GTK_ZIP="$DOWNLOADS/$GTK_BUNDLE"
PIDGIN_TAR="$DOWNLOADS/pidgin-$PIDGIN_VERSION.tar.bz2"

PIDGIN_ZIP_URL="https://sourceforge.net/projects/pidgin/files/Pidgin/$PIDGIN_VERSION/pidgin-$PIDGIN_VERSION-win32-bin.zip/download"
GTK_ZIP_URL="https://download.gnome.org/binaries/win32/gtk+/2.24/$GTK_BUNDLE"
PIDGIN_TAR_URL="https://sourceforge.net/projects/pidgin/files/Pidgin/$PIDGIN_VERSION/pidgin-$PIDGIN_VERSION.tar.bz2/download"

# -------------------------------------------------------------- pinned sums
# SHA-256 pins of the archives above, taken from their publishers:
#
#  - pidgin-2.14.14-win32-bin.zip and pidgin-2.14.14.tar.bz2: the official
#    ".sha256sum" files published by the Pidgin project next to the
#    archives in the same SourceForge directory (each file also ships a
#    GPG ".asc" signature; verifying that signature is an extra step for
#    the extra-careful). Independently cross-checked when pinning
#    against the CRUX ports signature for the tarball and against the
#    copy already in the local cache.
#  - gtk+-bundle_2.24.10-20120208_win32.zip: the GNOME win32 binary
#    directory is published without checksum files, so this pin comes
#    from the documentation of kgraefe/pidgin-master-password, a Pidgin
#    plugin project that ships the very same bundle for its Windows
#    instructions; it matched the copy already in the local cache, and
#    npackd.org lists a matching SHA-1 of the same file as a second
#    cross-check.
#
# The pins catch corrupted caches, incomplete downloads and replaced
# files. They are not a replacement for the upstream GPG signatures.

declare -A PINNED_SHA256=(
	["pidgin-$PIDGIN_VERSION-win32-bin.zip"]="8bfb5f5ba835defcf62ce562b58b6c4940a246445ef817f381133a007668769c"
	["$GTK_BUNDLE"]="f5ce173f50690c2dc7fa91b9b5c80c7422cde3ee23610b53e0929557dd8ee67e"
	["pidgin-$PIDGIN_VERSION.tar.bz2"]="0ffc9994def10260f98a55cd132deefa8dc4a9835451cc0e982747bd458e2356"
)

# ---------------------------------------------------------------- components
# Component = one extracted, published directory.  The required files are
# exactly what scripts/build-win32.sh consumes, per its own checks, its
# compile/link flags and the plugin's includes (not a generic file list):
#  - pidgin-bin: libpurple.dll is the input for the import-library
#    generation (pidgin.exe is in the zip for running a portable Pidgin,
#    but the build itself does not read it);
#  - gtk: the two -I header roots and the three import libraries that
#    -lglib-2.0 -lgobject-2.0 -lgmodule-2.0 actually resolve to;
#  - pidgin-src: the libpurple headers scripts/build-win32.sh checks and
#    that src/*.c includes directly.

PIDGIN_BIN_DIR="$PREFIX/pidgin/pidgin-$PIDGIN_VERSION-win32bin"
GTK_DIR="$PREFIX/gtk"
PIDGIN_SRC_DIR="$PREFIX/pidgin-src/pidgin-$PIDGIN_VERSION"

COMP_NAMES=("pidgin Windows binaries" "GTK+ bundle" "pidgin source headers")
COMP_ARCHIVES=("$PIDGIN_ZIP" "$GTK_ZIP" "$PIDGIN_TAR")
COMP_URLS=("$PIDGIN_ZIP_URL" "$GTK_ZIP_URL" "$PIDGIN_TAR_URL")
COMP_DESTS=("$PIDGIN_BIN_DIR" "$GTK_DIR" "$PIDGIN_SRC_DIR")
# ";"-separated required files inside each component directory.
COMP_FILES=(
	"libpurple.dll"
	"include/glib-2.0/glib.h;lib/glib-2.0/include/glibconfig.h;lib/libglib-2.0.dll.a;lib/libgobject-2.0.dll.a;lib/libgmodule-2.0.dll.a"
	"libpurple/prpl.h;libpurple/plugin.h;libpurple/purple.h;libpurple/version.h;libpurple/account.h;libpurple/conversation.h"
)

die() {
	echo "error: $*" >&2
	exit 1
}

sha256_of() { # <file>
	local sum
	read -r sum _ < <(sha256sum "$1")
	printf '%s' "$sum"
}

component_ok() { # <dir> ";"-separated files
	local dir="$1"
	local -a files
	IFS=';' read -r -a files <<<"$2"
	[[ -d "$dir" ]] || return 1
	local f
	for f in "${files[@]}"; do
		[[ -s "$dir/$f" ]] || return 1
	done
	return 0
}

missing_files_of() { # <dir> ";"-separated files — prints the absent ones
	local dir="$1"
	local -a files
	IFS=';' read -r -a files <<<"$2"
	local f
	for f in "${files[@]}"; do
		[[ -s "$dir/$f" ]] || printf '%s ' "$f"
	done
}

mkdir -p "$DOWNLOADS" "$PREFIX"

# ------------------------------------------------------- inspect what exists
# Nothing is downloaded yet: first decide, per component, whether the
# archive and the extracted directory are complete and intact.

COMP_OK=()      # yes/no — extracted component complete
ARCH_PRESENT=() # yes/no — archive in the cache
COMP_NOTE=()    # human-readable status for the summary
COMP_TODO=()    # yes/no — component needs extraction this run

for i in "${!COMP_NAMES[@]}"; do
	archive="${COMP_ARCHIVES[$i]}"
	archive_name="${archive##*/}"
	destdir="${COMP_DESTS[$i]}"
	files="${COMP_FILES[$i]}"

	if [[ ! -s "$archive" ]]; then
		ARCH_PRESENT[$i]=no
	else
		ARCH_PRESENT[$i]=yes
		actual="$(sha256_of "$archive")"
		if [[ "$actual" != "${PINNED_SHA256[$archive_name]}" ]]; then
			die "cached archive $archive_name does not match its pinned SHA-256
  file:    $archive
  actual:  $actual
  pinned:  ${PINNED_SHA256[$archive_name]}
The cached file is damaged or was replaced. Nothing was downloaded yet.
To re-download it:
  rm '$archive'
  scripts/fetch-win32-deps.sh"
		fi
	fi

	if component_ok "$destdir" "$files"; then
		COMP_OK[$i]=yes
		COMP_NOTE[$i]="ok"
		COMP_TODO[$i]=no
	else
		COMP_OK[$i]=no
		COMP_NOTE[$i]="incomplete (missing: $(missing_files_of "$destdir" "$files"))"
		COMP_TODO[$i]=yes
	fi
done

# -------------------------------------------------------------- preflight
# Only the tools this run will actually use are required. The healthy
# complete cache needs no curl, no 7z and no tar; a missing tool aborts
# BEFORE anything is downloaded or extracted. On a fresh machine every
# tool is checked before the first byte of the archives moves.

some_archive_present=no
any_todo=no
for i in "${!COMP_NAMES[@]}"; do
	[[ ${ARCH_PRESENT[$i]} == yes ]] && some_archive_present=yes
	[[ ${COMP_TODO[$i]} == yes ]] && any_todo=yes
done

if [[ $any_todo == no && $some_archive_present == no ]]; then
	# Nothing to verify, download or extract: no tools needed this run.
	:
else
	declare -a NEED_TOOLS=() NEED_REASON=() NEED_PKG=()

	# sha256sum verifies both cached and freshly downloaded archives.
	NEED_TOOLS+=("sha256sum")
	NEED_REASON+=("verifies the pinned SHA-256 checksums of the archives")
	NEED_PKG+=("coreutils")

	download_needed=no
	need_7z=no
	need_tar=no
	for i in "${!COMP_NAMES[@]}"; do
		[[ ${COMP_TODO[$i]} != yes ]] && continue
		if [[ ${ARCH_PRESENT[$i]} != yes ]]; then
			download_needed=yes
		fi
		case "${COMP_ARCHIVES[$i]}" in
		*.zip) need_7z=yes ;;
		*.tar.bz2) need_tar=yes ;;
		esac
	done

	if [[ $download_needed == yes ]]; then
		NEED_TOOLS+=("curl")
		NEED_REASON+=("downloads the dependency archives")
		NEED_PKG+=("curl")
	fi
	if [[ $need_7z == yes ]]; then
		NEED_TOOLS+=("7z")
		NEED_REASON+=("extracts the .zip archives (Pidgin Windows binaries and the GTK+ bundle)")
		NEED_PKG+=("7zip")
	fi
	if [[ $need_tar == yes ]]; then
		NEED_TOOLS+=("tar")
		NEED_REASON+=("unpacks the Pidgin source .tar.bz2")
		NEED_PKG+=("tar")
		NEED_TOOLS+=("bzip2")
		NEED_REASON+=("bzip2 decompression used by tar -xjf")
		NEED_PKG+=("bzip2")
	fi

	declare -a MISS=() MISS_HINT=()
	for j in "${!NEED_TOOLS[@]}"; do
		cmd="${NEED_TOOLS[$j]}"
		if ! command -v "$cmd" >/dev/null 2>&1; then
			MISS+=("$cmd — ${NEED_REASON[$j]}")
			[[ " ${MISS_HINT[*]} " != *" ${NEED_PKG[$j]} "* ]] && MISS_HINT+=("${NEED_PKG[$j]}")
		fi
	done
	if [[ ${#MISS[@]} -gt 0 ]]; then
		{
			echo "error: missing required commands:"
			for m in "${MISS[@]}"; do
				echo "  $m"
			done
			echo "On Arch Linux install them first, then re-run, e.g.:"
			echo "  sudo pacman -S --needed ${MISS_HINT[*]}"
		} >&2
		exit 1
	fi
fi

# ---------------------------------------------------------------- download
for i in "${!COMP_NAMES[@]}"; do
	[[ ${COMP_TODO[$i]} != yes ]] && continue
	archive="${COMP_ARCHIVES[$i]}"
	archive_name="${archive##*/}"
	url="${COMP_URLS[$i]}"
	[[ ${ARCH_PRESENT[$i]} == yes ]] && continue

	echo "downloading: $url"
	if ! curl --fail --location --retry 3 --output "$archive.part" "$url"; then
		rm -f "$archive.part"
		die "failed to download $archive_name"
	fi
	actual="$(sha256_of "$archive.part")"
	if [[ "$actual" != "${PINNED_SHA256[$archive_name]}" ]]; then
		rm -f "$archive.part"
		die "downloaded $archive_name does not match its pinned SHA-256
  actual: $actual
  pinned: ${PINNED_SHA256[$archive_name]}
The incomplete download was removed. Check the network (or compare the
checksums manually) and re-run: scripts/fetch-win32-deps.sh"
	fi
	# Publish only the verified file: a healthy cache is never replaced by
	# an unverified partial download.
	mv "$archive.part" "$archive"
	ARCH_PRESENT[$i]=yes
done

# ----------------------------------------------------------------- extract
publish_component() { # <name> <inner> <final>
	local name="$1" inner="$2" final="$3"
	mkdir -p "$(dirname "$final")"
	if [[ -e "$final" ]]; then
		# Only reached when the existing copy failed the checks above.
		local aside
		aside="$final.broken-$(date +%Y%m%d-%H%M%S)-$$"
		mv "$final" "$aside"
		echo "note: the previous $name directory was damaged (it failed the"
		echo "      required-files check); its copy is kept at:"
		echo "      $aside"
		echo "      Delete it once you are satisfied with the repair."
	fi
	mv "$inner" "$final"
}

for i in "${!COMP_NAMES[@]}"; do
	[[ ${COMP_TODO[$i]} != yes ]] && continue
	name="${COMP_NAMES[$i]}"
	archive="${COMP_ARCHIVES[$i]}"
	archive_name="${archive##*/}"
	files="${COMP_FILES[$i]}"
	destdir="${COMP_DESTS[$i]}"

	echo "extracting: $archive_name -> $destdir"
	mkdir -p "$STAGING"
	stage="$(mktemp -d "$STAGING/extract.XXXXXX")"

	if [[ "$archive" == *.zip ]]; then
		if ! 7z x -y -o"$stage" "$archive" >/dev/null; then
			rm -rf "$stage"
			die "7z failed to extract $archive_name"
		fi
	else
		if ! tar -xjf "$archive" -C "$stage"; then
			rm -rf "$stage"
			die "tar failed to extract $archive_name"
		fi
	fi

	inner="$stage"
	if [[ "$archive" == "$PIDGIN_ZIP" ]]; then
		inner="$stage/pidgin-$PIDGIN_VERSION-win32bin"
	elif [[ "$archive" == "$PIDGIN_TAR" ]]; then
		inner="$stage/pidgin-$PIDGIN_VERSION"
	fi

	if ! component_ok "$inner" "$files"; then
		rm -rf "$stage"
		die "checksum-verified $archive_name is missing expected files:
$(missing_files_of "$inner" "$files")
This suggests the expectations above are wrong for this archive; please
report it with the archive name."
	fi

	publish_component "$name" "$inner" "$destdir"
	rm -rf "$stage"
	COMP_OK[$i]=yes
	COMP_NOTE[$i]="re-extracted from the verified archive"
done

# ----------------------------------------------------------------- summary
all_ok=yes
for i in "${!COMP_NAMES[@]}"; do
	archive_name="${COMP_ARCHIVES[$i]##*/}"
	if [[ ${ARCH_PRESENT[$i]} == yes ]]; then
		archive_state="checksum ok"
	else
		archive_state="not cached (extracted component already complete)"
	fi
	if [[ ${COMP_OK[$i]} == yes ]]; then
		echo "  ${COMP_NAMES[$i]} — ${COMP_NOTE[$i]}; archive: $archive_state"
	else
		# Unreachable: damaged components are either repaired above or die.
		echo "  ${COMP_NAMES[$i]} — ${COMP_NOTE[$i]}; archive: $archive_state"
		all_ok=no
	fi
done

if [[ $all_ok != yes ]]; then
	die "some components are still not ready; re-run for details"
fi

cat <<EOF
Windows dependencies are ready:

  Pidgin binaries: $PIDGIN_BIN_DIR
  GTK+ bundle:     $GTK_DIR
  Pidgin source:   $PIDGIN_SRC_DIR

Next: scripts/build-win32.sh
EOF
