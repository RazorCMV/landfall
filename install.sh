#!/bin/sh
# Installs, updates or removes landfall.
#
#   curl -fsSL https://raw.githubusercontent.com/akunbeben/landfall/main/install.sh | sh
#   curl -fsSL https://raw.githubusercontent.com/akunbeben/landfall/main/install.sh | sh -s -- --uninstall
#
# It uses only tools that come with macOS, needs no sudo and writes only to your home folder.
# The braces make sh read all of it before it runs anything, so a download that breaks off
# does nothing.
{
set -eu

REPO=https://github.com/akunbeben/landfall
ASSET=landfall-macos-arm64.tar.gz
LABEL=dev.landfall.daemon

usage() {
    cat <<'TEXT'
Usage: install.sh [options]
  --login          Start landfall now and at every login. Do not ask.
  --no-login       Do not start it at login. Do not ask.
  --version X.Y.Z  Install that release instead of the latest one.
  --binary FILE    Install this file instead of a release.
  --uninstall      Stop landfall and remove it. Your config stays.
  --purge          Like --uninstall, and remove the config, the saved layout and the log.
TEXT
}

say() { printf '%s\n' "$*"; }
fail() { printf 'landfall: %s\n' "$*" >&2; exit 1; }

check_mac() {
    [ "$(uname -s)" = Darwin ] || fail "landfall runs on macOS only."
    # A shell under Rosetta says x86_64 on Apple silicon, so ask for the hardware.
    [ "$(sysctl -n hw.optional.arm64 2>/dev/null || echo 0)" = 1 ] ||
        fail "landfall needs a Mac with Apple silicon. This one has an Intel chip."
    macos=$(sw_vers -productVersion)
    [ "${macos%%.*}" -ge 15 ] || fail "landfall needs macOS 15 or later. This Mac has $macos."
}

# Puts the released binary at $tmp/landfall.
download() {
    # LANDFALL_DOWNLOAD names another place that holds the two files. The tests use it.
    if [ -n "${LANDFALL_DOWNLOAD:-}" ]; then
        from=$LANDFALL_DOWNLOAD
    elif [ -n "$version" ]; then
        from=$REPO/releases/download/v$version
    else
        from=$REPO/releases/latest/download
    fi
    say "Downloading landfall ${version:-(latest release)}"
    for file in "$ASSET" "$ASSET.sha256"; do
        curl -fsSL --retry 2 --connect-timeout 20 -o "$tmp/$file" "$from/$file" ||
            fail "cannot download $from/$file. Nothing was changed."
    done
    (cd "$tmp" && shasum -a 256 -c "$ASSET.sha256" >/dev/null 2>&1) ||
        fail "the download does not match its checksum. Nothing was changed. Try again."
    tar -xzf "$tmp/$ASSET" -C "$tmp" landfall || fail "cannot unpack the download. Nothing was changed."
}

# The rename replaces the file in one step. A landfall that runs keeps its old file.
place() {
    [ ! -d "$bin" ] || fail "$bin is a folder. Move it away and run this again."
    mkdir -p "$bin_dir"
    cp "$1" "$bin_dir/.landfall.new"
    chmod 755 "$bin_dir/.landfall.new"
    xattr -d com.apple.quarantine "$bin_dir/.landfall.new" 2>/dev/null || :
    new=$("$bin_dir/.landfall.new" --version) || {
        rm -f "$bin_dir/.landfall.new"
        fail "the new landfall does not run on this Mac. Nothing was changed."
    }
    mv -f "$bin_dir/.landfall.new" "$bin"
}

# What macOS ties the Accessibility permission to.
identity() { codesign -d -r- "$1" 2>/dev/null || :; }

path_hint() {
    case ":$PATH:" in *":$bin_dir:"*) return ;; esac
    say ""
    say "$bin_dir is not on your PATH. Run this line, then open a new terminal:"
    case ${SHELL:-} in
        */fish) say "  fish_add_path $bin_dir" ;;
        */bash) say "  echo 'export PATH=\"$bin_dir:\$PATH\"' >> ~/.bash_profile" ;;
        *) say "  echo 'export PATH=\"$bin_dir:\$PATH\"' >> ~/.zprofile" ;;
    esac
}

# The script itself arrives on standard input, so the answer has to come from the terminal.
ask_login() {
    [ -z "$login" ] || return 0
    login=no
    if [ -t 1 ] && (: </dev/tty) 2>/dev/null; then
        printf 'Start landfall now and at every login? [Y/n] '
        read -r answer </dev/tty || answer=n
        case $answer in [Nn]*) ;; *) login=yes ;; esac
    fi
}

install_it() {
    check_mac
    tmp=$(mktemp -d)
    trap 'rm -rf "$tmp"' EXIT
    trap 'exit 130' INT TERM HUP
    old='' known=''
    if [ -x "$bin" ]; then
        old=$("$bin" --version 2>/dev/null || echo "another version")
        known=$(identity "$bin")
    fi
    if [ -n "$binary" ]; then
        [ -f "$binary" ] || fail "there is no file $binary."
        cp "$binary" "$tmp/landfall"
    else
        download
    fi
    place "$tmp/landfall"
    if [ -n "$old" ]; then say "Updated $bin from $old to $new"; else say "Installed $new to $bin"; fi
    path_hint
    say ""
    if [ -f "$job" ]; then
        "$bin" service restart || fail "the new version is installed, but the service did not restart."
        [ "$known" != "$(identity "$bin")" ] || return 0
        say ""
        say "macOS does not recognise this file as the landfall that you allowed. Allow it again:"
        say "1. Open System Settings, Privacy & Security, Accessibility. macOS 27 names the list"
        say "   Device Control and Data Access. Remove landfall with the minus button."
        say "2. Run: $bin service restart"
        say "3. Turn on landfall in the list."
        return
    fi
    ask_login
    if [ "$login" = yes ]; then
        "$bin" service install || fail "landfall is installed, but the service did not start."
        say "One step is left. Turn on landfall in System Settings, Privacy & Security, Accessibility."
        say "macOS 27 names the list Device Control and Data Access. landfall starts once it is on."
    else
        say "Start it with: landfall"
        say "macOS then asks you to allow your terminal under Accessibility."
        say "To start it at every login instead: landfall service install"
    fi
}

uninstall_it() {
    if [ -x "$bin" ]; then
        if [ -f "$job" ]; then "$bin" service uninstall || fail "the service did not stop. Nothing was removed."; fi
        "$bin" kill >/dev/null 2>&1 || :
    elif [ -f "$job" ]; then
        launchctl bootout "gui/$(id -u)/$LABEL" 2>/dev/null || :
        rm -f "$job"
    fi
    if [ -e "$bin" ] || [ -L "$bin" ]; then
        rm -f "$bin"
        say "Removed $bin"
    else
        say "There is no landfall in $bin_dir."
    fi
    if [ "$action" = purge ]; then
        rm -rf "$HOME/.config/landfall" "${XDG_STATE_HOME:-$HOME/.local/state}/landfall" "$HOME/Library/Logs/landfall.log"
        say "Removed the config, the saved layout and the log."
    else
        say "Your config is still in ~/.config/landfall."
    fi
    say "You can remove landfall from System Settings, Privacy & Security, Accessibility."
}

main() {
    action=install login='' version='' binary=''
    while [ $# -gt 0 ]; do
        case $1 in
            --login) login=yes ;;
            --no-login) login=no ;;
            --version) [ $# -ge 2 ] || fail "--version needs a number, for example 0.4.0."; version=${2#v}; shift ;;
            --binary) [ $# -ge 2 ] || fail "--binary needs a file."; binary=$2; shift ;;
            --uninstall) action=uninstall ;;
            --purge) action=purge ;;
            -h | --help) usage; exit 0 ;;
            *) usage >&2; fail "unknown option $1" ;;
        esac
        shift
    done
    [ -n "${HOME:-}" ] || fail "HOME is not set."
    [ "$(id -u)" != 0 ] || fail "run this as yourself, without sudo."
    bin_dir=$HOME/.local/bin
    bin=$bin_dir/landfall
    job=$HOME/Library/LaunchAgents/$LABEL.plist
    if [ "$action" = install ]; then install_it; else uninstall_it; fi
}

main "$@"
exit
}
