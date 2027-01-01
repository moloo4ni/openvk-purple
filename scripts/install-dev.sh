#!/usr/bin/env bash
#
# Install, back up, restore, or remove the development build of the plugin
# in the current user's Pidgin profile.
#
# Usage: scripts/install-dev.sh [install|restore|uninstall]
#
#   install    (default) copy build/openvk.so into the Pidgin plugin
#              directory; replaces an existing copy and keeps the previous
#              one as openvk.so.bak
#   restore    make openvk.so.bak the active plugin again (the backup copy
#              is consumed)
#   uninstall  remove openvk.so and the protocol icons this script
#              installs; a remaining openvk.so.bak is kept so a previous
#              version can still be restored
#
# Close Pidgin before running any of these commands. A running Pidgin keeps
# the plugin loaded in memory, so the file changes take effect only after
# Pidgin is restarted. The script never overwrites a loaded module in
# place: it stages the new file beside it and switches to it with atomic
# renames, so an interrupted run cannot leave a half-written plugin.
#
# Directories:
#   PURPLE_PLUGIN_DIR  destination for openvk.so, default ~/.purple/plugins;
#                      for a non-standard Pidgin profile started with
#                      "pidgin -c <profile>", set this to <profile>/plugins
#   OPENVK_BUILD_DIR   build output, default <repo>/build
#   OPENVK_ICON_DIR    system protocol icon directory, default
#                      <pidgin datadir>/pixmaps/pidgin/protocols
#
# Pidgin 2 loads protocol icons from the compiled-in DATADIR (usually
# /usr/share), not from the profile directory. If the system icon directory
# is not writable, the script prints the commands needed to install the
# icons with doas. Icons for a non-standard profile go to that profile's
# pixmaps/pidgin/protocols tree.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="${OPENVK_BUILD_DIR:-$ROOT/build}"
PLUGIN_DIR="${PURPLE_PLUGIN_DIR:-$HOME/.purple/plugins}"
PLUGIN_DIR="${PLUGIN_DIR%/}"
PLUGIN="$PLUGIN_DIR/openvk.so"
BACKUP="$PLUGIN_DIR/openvk.so.bak"

# The profile root for the user-side icon tree: a plugin dir ending in
# "plugins" belongs to the profile dir next to it; everything else falls
# back to the default profile.
PROFILE_ROOT="$HOME/.purple"
if [[ -n "${PURPLE_PLUGIN_DIR:-}" ]]; then
	if [[ "${PLUGIN_DIR##*/}" == "plugins" ]]; then
		PROFILE_ROOT="${PLUGIN_DIR%/*}"
		PROFILE_ROOT="${PROFILE_ROOT%/}"
	fi
fi

PIDGIN_DATADIR="$(pkg-config --variable=datadir pidgin 2>/dev/null || echo /usr/share)"
SYSTEM_ICON_DIR="${OPENVK_ICON_DIR:-$PIDGIN_DATADIR/pixmaps/pidgin/protocols}"
USER_ICON_DIR="$PROFILE_ROOT/pixmaps/pidgin/protocols"

die() {
	echo "error: $*" >&2
	exit 1
}

usage() {
	sed -n '2,/^$/p' "$0" | sed 's/^# \{0,1\}//'
}

warn_if_pidgin_running() {
	echo "note: close Pidgin before changing the plugin; the running copy"
	echo "      stays loaded until Pidgin is restarted."
	if command -v pgrep >/dev/null 2>&1 && pgrep -x pidgin >/dev/null 2>&1; then
		echo "WARNING: Pidgin appears to be running right now." >&2
		echo "         Stop it completely, then run this script again," >&2
		echo "         so the new version is actually picked up." >&2
	fi
}

install_icons() {
	for size in 16 22 48; do
		mkdir -p "$USER_ICON_DIR/$size"
		cp "$ROOT/data/openvk-$size.png" "$USER_ICON_DIR/$size/openvk.png"
	done
	echo "installed profile protocol icons to $USER_ICON_DIR"

	if [[ -w "$SYSTEM_ICON_DIR" ]]; then
		for size in 16 22 48; do
			mkdir -p "$SYSTEM_ICON_DIR/$size"
			cp "$ROOT/data/openvk-$size.png" "$SYSTEM_ICON_DIR/$size/openvk.png"
		done
		echo "installed system protocol icons to $SYSTEM_ICON_DIR"
	else
		echo
		echo "note: Pidgin 2 reads protocol icons from:"
		echo "      $SYSTEM_ICON_DIR"
		echo "      That directory is not writable. To install the icon, run:"
		for size in 16 22 48; do
			echo "      doas install -Dm644 '$ROOT/data/openvk-$size.png' '$SYSTEM_ICON_DIR/$size/openvk.png'"
		done
	fi
}

remove_icons() {
	for size in 16 22 48; do
		rm -f "$USER_ICON_DIR/$size/openvk.png"
	done
	echo "removed profile protocol icons from $USER_ICON_DIR"

	local failed=0
	for size in 16 22 48; do
		local file="$SYSTEM_ICON_DIR/$size/openvk.png"
		if [[ -e "$file" ]]; then
			rm -f "$file" || failed=1
		fi
	done
	if [[ $failed -eq 1 ]]; then
		echo
		echo "note: some system protocol icons could not be removed:"
		echo "      $SYSTEM_ICON_DIR"
		echo "      To remove them yourself, run:"
		for size in 16 22 48; do
			echo "      doas rm '$SYSTEM_ICON_DIR/$size/openvk.png'"
		done
	else
		echo "removed system protocol icons from $SYSTEM_ICON_DIR"
	fi
}

do_install() {
	[[ -f "$BUILD/openvk.so" ]] \
		|| die "build output not found: $BUILD/openvk.so (run meson compile -C build first)"

	mkdir -p "$PLUGIN_DIR"

	# Stage the new module inside the destination directory and verify the
	# copy before touching anything that is already installed.
	local staged
	staged="$PLUGIN_DIR/.openvk.so.new.$$"
	if ! cp "$BUILD/openvk.so" "$staged"; then
		rm -f "$staged" 2>/dev/null || true
		die "could not copy $BUILD/openvk.so into $PLUGIN_DIR; check directory permissions (is Pidgin holding it?)"
	fi
	if ! cmp -s "$BUILD/openvk.so" "$staged"; then
		rm -f "$staged"
		die "staged copy does not match the build output: $BUILD/openvk.so"
	fi

	# Keep the previous module as the single, predictably named backup.
	# The stages below only rename within the same directory, so every step
	# is atomic: an interrupted run leaves either the old or the new module,
	# never a partially-written file.
	local had_backup=no
	if [[ -e "$PLUGIN" ]]; then
		mv -f "$PLUGIN" "$BACKUP"
		had_backup=yes
	fi
	if ! mv -f "$staged" "$PLUGIN"; then
		# Put the previous module back before giving up.
		if [[ $had_backup == yes ]]; then
			mv -f "$BACKUP" "$PLUGIN" || true
		fi
		rm -f "$staged" 2>/dev/null || true
		die "could not move the new module into place: $PLUGIN"
	fi

	echo "installed plugin:"
	echo "  $PLUGIN"
	if [[ $had_backup == yes ]]; then
		echo "previous version saved as:"
		echo "  $BACKUP"
		echo "roll back with: scripts/install-dev.sh restore"
	fi

	install_icons

	cat <<EOF

Start Pidgin with debug output:
  pidgin -d 2>&1 | grep -E 'openvk|OpenVK'
EOF
}

do_restore() {
	[[ -f "$BACKUP" ]] || die "no backup to restore: $BACKUP (backups are created by 'install' when a previous version exists)"
	mv -f "$BACKUP" "$PLUGIN"
	echo "restored plugin from backup:"
	echo "  $PLUGIN"
}

do_uninstall() {
	if [[ -e "$PLUGIN" ]]; then
		rm -f "$PLUGIN"
		echo "removed plugin:"
		echo "  $PLUGIN"
	else
		echo "plugin not present (nothing to remove): $PLUGIN"
	fi

	remove_icons

	if [[ -e "$BACKUP" ]]; then
		echo
		echo "kept the backup so you can still go back:"
		echo "  $BACKUP"
		echo "restore it with: scripts/install-dev.sh restore"
		echo "or remove it with: rm '$BACKUP'"
	else
		echo "no backup present."
	fi
}

action="${1:-install}"
case "$action" in
install | restore | uninstall)
	:
	;;
-h | --help | help)
	usage
	exit 0
	;;
*)
	usage >&2
	die "unknown command: $action"
	;;
esac

warn_if_pidgin_running

"do_$action"
