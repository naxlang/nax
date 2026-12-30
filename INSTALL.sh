#!/usr/bin/env bash
# Installs Nax to ~/.nax on macOS and Linux:
#
#   curl -fsSL https://naxlang.org/install | bash
#
# A specific release:   ... | bash -s v0.8.0
# Another directory:    ... | NAX_INSTALL=/opt/nax bash
#
# Run it again to update, "nax update" does the same.
set -euo pipefail

red='' green='' dim='' bold='' reset=''
if [[ -t 1 ]]; then
    red=$'\033[0;31m' green=$'\033[0;32m' dim=$'\033[0;2m' bold=$'\033[1m' reset=$'\033[0m'
fi

error() {
    echo "${red}error${reset}: $*" >&2
    exit 1
}

info() {
    echo "${dim}$*${reset}"
}

tildify() {
    case $1 in
    "$HOME"/*) echo "~${1#"$HOME"}" ;;
    *) echo "$1" ;;
    esac
}

sha256() {
    if command -v sha256sum >/dev/null; then
        sha256sum "$1"
    else
        shasum -a 256 "$1"
    fi | cut -d ' ' -f 1
}

# Puts the directory in front of PATH in the configuration of the user's shell
add_to_path() {
    local config='' line="export PATH=\"$1:\$PATH\"" file
    case $(basename "${SHELL:-}") in
    zsh)
        config=${ZDOTDIR:-$HOME}/.zshrc
        refresh_command="exec $SHELL"
        ;;
    bash)
        config=$HOME/.bashrc
        # Terminals on macOS open login shells, which read the first of these instead
        if [[ $(uname -s) = Darwin ]]; then
            config=$HOME/.bash_profile
            for file in .bash_profile .bash_login .profile; do
                if [[ -e $HOME/$file ]]; then
                    config=$HOME/$file
                    break
                fi
            done
        fi
        refresh_command="source $(tildify "$config")"
        ;;
    fish)
        config=${XDG_CONFIG_HOME:-$HOME/.config}/fish/config.fish
        line="set --export PATH \"$1\" \$PATH"
        refresh_command="source $(tildify "$config")"
        ;;
    esac

    if [[ $config ]] && grep -qsF "$1" "$config"; then
        return
    fi
    if [[ $config ]] && printf '\n# nax\n%s\n' "$line" 2>/dev/null >>"$config"; then
        info "Added $(tildify "$1") to PATH in $(tildify "$config")"
    else
        refresh_command=$line
        info "Add this line to the configuration of your shell to have nax in PATH:"
        echo
        echo "  ${bold}$line${reset}"
    fi
    echo
}

# Everything runs from here, called on the last line: a script cut off by a
# broken connection does nothing.
main() {
    [[ $# -le 1 ]] || error 'too many arguments, the only one is the release to install (e.g. "v0.8.0")'

    cat <<'BANNER'
 _   _
| \ | | __ ___  __
|  \| |/ _` \ \/ /
| |\  | (_| |>  <
|_| \_|\__,_/_/\_\

BANNER

    local platform target
    platform=$(uname -ms)
    case $platform in
    'Darwin arm64') target=darwin-arm64 ;;
    'Darwin x86_64')
        target=darwin-amd64
        # A shell under Rosetta 2 reports x86_64 on Apple silicon
        if [[ $(sysctl -n sysctl.proc_translated 2>/dev/null) = 1 ]]; then
            target=darwin-arm64
        fi
        ;;
    'Linux x86_64') target=linux-amd64 ;;
    'Linux aarch64' | 'Linux arm64') target=linux-arm64 ;;
    *) error "no Nax package for $platform, only for macOS and Linux on x86_64 and arm64" ;;
    esac

    local releases=https://github.com/naxlang/nax/releases tag=${1:-}
    if [[ -z $tag ]]; then
        # The page of the latest release redirects to its tag. The API would do
        # too, but allows only 60 requests per hour and address.
        tag=$(curl -fsSLI -o /dev/null -w '%{url_effective}' "$releases/latest") ||
            error "failed to look up the latest release at $releases/latest"
        tag=${tag##*/}
    fi

    local install_dir=${NAX_INSTALL:-$HOME/.nax}
    if ! mkdir -p "$install_dir" || [[ ! -w $install_dir ]]; then
        error "no permission to write to $install_dir, use sudo or set NAX_INSTALL to another directory"
    fi
    install_dir=$(cd "$install_dir" && pwd)
    local bin_dir=$install_dir/bin name
    # These are replaced below, so they must not be the ones of /usr/local or of the source of Nax
    for name in bin lib std; do
        if [[ -e $install_dir/$name && ! (-e $bin_dir/nax && -e $install_dir/std/builtin) ]]; then
            error "$install_dir/$name does not belong to an installation of Nax, set NAX_INSTALL to another directory"
        fi
    done

    # In the same file system, so that the files only have to be renamed.
    # Not local, the trap runs after main.
    tmp_dir=$(mktemp -d "$install_dir/tmp.XXXXXX")
    trap 'rm -rf "$tmp_dir"' EXIT

    local package=nax-$tag-$target.tar.gz
    info "Downloading $package"
    curl -fL --progress-bar -o "$tmp_dir/$package" "$releases/download/$tag/$package" ||
        error "failed to download $releases/download/$tag/$package"
    curl -fsSL -o "$tmp_dir/SHA256SUMS" "$releases/download/$tag/SHA256SUMS" ||
        error "failed to download $releases/download/$tag/SHA256SUMS"
    grep -qxF "$(sha256 "$tmp_dir/$package")  $package" "$tmp_dir/SHA256SUMS" ||
        error "the checksum of $package is wrong, please try again"

    # -o: unpacked by root, the files belong to root and not to the user of the build machine
    tar -xzof "$tmp_dir/$package" -C "$tmp_dir" || error "failed to extract $package"
    # Before an installation that works is replaced
    local version
    version=$("$tmp_dir/nax/bin/nax" -v) || error "$package does not run on this system"

    # Only what the package holds is replaced, npkg keeps its cache in ~/.nax/package
    mkdir "$tmp_dir/old"
    local path
    for path in "$tmp_dir"/nax/*; do
        name=${path##*/}
        if [[ -e $install_dir/$name ]]; then
            mv "$install_dir/$name" "$tmp_dir/old/"
        fi
        mv "$path" "$install_dir/"
    done

    echo "${green}Nax was installed to ${bold}$(tildify "$install_dir")${reset}"
    echo "$version"
    echo

    refresh_command=''
    if [[ ! $(command -v nax) -ef $bin_dir/nax ]]; then
        add_to_path "$bin_dir"
    fi
    # Where the installer put Nax before
    if [[ -x /usr/local/nax/bin/nax && ! /usr/local/nax -ef $install_dir ]]; then
        info "The older Nax in /usr/local/nax is not used anymore, to remove it: sudo rm -rf /usr/local/nax"
        echo
    fi
    info 'To get started, run:'
    echo
    if [[ $refresh_command ]]; then
        echo "  ${bold}$refresh_command${reset}"
    fi
    echo "  ${bold}nax -h${reset}"
}

main "$@"
