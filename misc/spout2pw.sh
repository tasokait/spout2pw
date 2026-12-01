#!/usr/bin/env bash
set -E

spout2pw="$(dirname "$(realpath "$0")")"

setup_logging() {
    zenity=
    kdialog=
    if [ -n "$WAYLAND_DISPLAY$DISPLAY" ] ; then
        zenity="$(which zenity 2>/dev/null || true)"
        kdialog="$(which kdialog 2>/dev/null || true)"
    fi
    if [ -n "$zenity" ] && [ -e "$zenity" ]; then
        show_info() {
            echo -e "** Spout2PW info: $*"
            [ "$quiet" == 1 ] && return
            $zenity --width=600 --title="Spout2PW" --info --text="$*" || true
        }
        show_warning() {
            echo -e "** Spout2PW warning: $*"
            [ "$quiet" == 1 ] && return
            $zenity --width=600 --title="Spout2PW warning" --warning --text="$*" || true
        }
        show_error() {
            echo -e "** Spout2PW error: $*"
            [ "$quiet" == 1 ] && return
            $zenity --width=600 --title="Spout2PW error" --error --text="$*" || true
        }
    elif [ -n "$kdialog" ] && [ -e "$kdialog" ]; then
        show_info() {
            echo -e "** Spout2PW info: $*"
            [ "$quiet" == 1 ] && return
            $kdialog --title="Spout2PW" --msgbox "$*" || true
        }
        show_warning() {
            echo -e "** Spout2PW warning: $*"
            [ "$quiet" == 1 ] && return
            $kdialog --title="Spout2PW warning" --sorry "$*" || true
        }
        show_error() {
            echo -e "** Spout2PW error: $*"
            [ "$quiet" == 1 ] && return
            $kdialog --title="Spout2PW error" --sorry "$*" || true
        }
    else
        show_info() {
            echo -e "** Spout2PW info: $*"
        }
        show_warning() {
            echo -e "** Spout2PW warning: $*"
        }
        show_error() {
            echo -e "** Spout2PW error: $*"
        }
    fi

    log() {
        echo "Spout2PW(debug): $*"
    }

    fatal() {
        show_error "$@"
        exit 1
    }

    trap 'fatal "Unexpected error on line $LINENO"' ERR
}

check_environment() {
    flatpak=0

    if [ -e /.flatpak-info ]; then
        flatpak=1
    fi

    home="$HOME"
    [ -z "$home" ] && home=~
    home="$(realpath "$home")"
}

verchk() {
    oldest=$(printf '%s\n' "$2" "$1" | sort -V | head -n1)
    log "  Version check: $1 >= $2, oldest: $oldest"
    [ "$oldest" = "$2" ] || return 1
}

check_pipewire() {
    [ "$SPOUT2PW_SKIP_PW_CHECK" = "1" ] && return 0
    pw_version="$(pw-dump | grep '"version": "' 2>/dev/null | head -n 1 | cut -d: -f2 | tr -d '", ')"
    [ -z "$pw_version" ] && fatal "Failed to check PipeWire daemon version"
    log "PipeWire version: $pw_version"

    if ! verchk "$pw_version" 1.2.7; then
        fatal "Your PipeWire version is too old ($pw_version).\n\nThe minimum supported version is 1.2.7.\n\nVisit lina.yt/oldpw for more info."
    fi
}

find_gbm_backends() {
    gbm_backend_paths="
        /usr/lib/x86_64-linux-gnu/GL/lib
        /usr/lib/x86_64-linux-gnu
        /usr/lib64
        /lib64
        /usr/lib
        /lib
    "

    gbm_backends=

    for libdir in $gbm_backend_paths; do
        if [ -d "$libdir"/gbm ]; then
            gbm_backends=$libdir/gbm
            break
        fi
    done

    if [ ! -d "$gbm_backends"  ]; then
        fatal "Failed to find GBM backend path"
    fi

    log "GBM backend path: $gbm_backends"
}

gbm_steamrt_workaround() {
    if [ -z "$1" ] || [ ! -d "$1" ] || [ ! -e "$1/VERSIONS.txt" ]; then
        log "Could not find Steam Runtime VERSIONS.txt at '$1', not checking for GBM workaround"
        return
    fi

    srt_version="$(cat "$1"/VERSIONS.txt | grep '^pressure-vessel' | cut -f2)"
    log "Steam Runtime version: $srt_version"
    if [ -z "$srt_version" ]; then
        log "  Invalid Steam Runtime version, assuming new and skipping GBM workaround"
        return
    fi
    if verchk "$srt_version" 0.20260218.0; then
        log "  Steam Runtime is new enough, skipping GBM workaround"
        return
    fi

    log "  Steam Runtime is old, applying GBM workaround"
    log "Staging GBM backends..."

    gbm_staging="$(mktemp --tmpdir=/tmp -d spout2pw-gbm.XXXXXXXXXX)"
    [ ! -d "$gbm_staging" ] && fatal "Failed to create staging directory for GBM backends"
    gbm_staging="$(realpath "$gbm_staging")"

    log "GBM backend staging path: $gbm_staging"

    trap "rm -vrf $gbm_staging" 1 2 3 6 15 EXIT

    for i in $gbm_backends/*; do
        base="$(basename "$i")"
        log "Staging GBM backend $base:"
        rp="$(realpath "$i")"
        if [ "$flatpak" = 1 ]; then
            src="/run/parent$rp"
        else
            src="/run/host$rp"
        fi
        dst="$gbm_staging/$base"
        log "  Linking $dst -> $src"
        ln -s "$src" "$dst"
    done

    export GBM_BACKENDS_PATH="$gbm_staging"
}

setup_wine() {
    fatal "Vanilla wine is not supported yet!"

    wineprefix="$WINEPREFIX"
}

steamrt_checkpath() {
    valid_basedirs="
        /media
        /mnt
        /run/media
        /home
        /opt
        /srv
        /var/tmp
        /tmp
"

    dirs=""
    for valid_base in "$home" $valid_basedirs ; do
        [ ! -e "$valid_base" ] && continue;
        if [[ "$spout2pw" == "$valid_base"/* ]]; then
            return 0
        fi
        dirs="$dirs$valid_base "
    done

    fatal \
"Spout2PW is installed at $spout2pw. This is incompatible with Steam Runtime.
Please move Spout2PW such that the full path starts with one of the following directories:

$dirs
"
}

setup_umu() {
    umu="$1"
    if [ -z "$PROTONPATH" ]; then
        export PROTONPATH="GE-Proton"
    fi

    log "Setting up Proton with umu-launcher ($PROTONPATH)..."

    # use `/usr/bin/env true` instead of `/bin/true` in case `true` is not installed in `/bin`
    # the WINEDLLPATH needs to be set in case spout2pw is already installed (the service is started)
    readarray -t umu_vars <<<"$(WINEDLLPATH="$spout2pw/spout2pw-dlls" UMU_LOG=1 "$umu" /usr/bin/env true 2>&1 | (tee >(cat - >&2) || cat -) | grep 'umu_run:.*=' | sed 's/.*: //')"

    for var in "${umu_vars[@]}"; do
        key="$(echo "$var" | cut -d= -f1)"
        val="$(echo "$var" | cut -d= -f2-)"
        case "$key" in
            PROTONPATH)
                protonpath="$val"
                ;;
            RUNTIMEPATH)
                runtimepath="$val"
                ;;
        esac
    done

    if [ "$UMU_NO_RUNTIME" != 1 ]; then
        steamrt_checkpath
        gbm_steamrt_workaround "$runtimepath"
    fi

    if [ -n "$WINEPREFIX" ]; then
        wineprefix="$WINEPREFIX"
    elif [ -n "$GAMEID" ]; then
        wineprefix="$home/Games/umu/$GAMEID/"
    else
        wineprefix="$home/Games/umu/umu-default/"
    fi

    if [ -z "$SPOUT2PW_INSTANCE" ]; then
        if [ ! -z "$GAMEID" ]; then
            export SPOUT2PW_INSTANCE="$GAMEID"
        elif [ ! -z "$WINEPREFIX" ]; then
            export SPOUT2PW_INSTANCE="$(basename "$WINEPREFIX")"
        fi
    fi

    run_in_prefix() {
        log "run_in_prefix: $@"

        PROTON_VERB=run \
        WINEPREFIX="$wineprefix" \
        PROTONPATH="$protonpath" "$umu" "$@"
    }

    wine_server=("/usr/bin/env" "WINEPREFIX=$wineprefix" "$protonpath/files/bin/wineserver")
}

setup_steam() {
    wineprefix="$STEAM_COMPAT_DATA_PATH/pfx"
    protonpath="$(echo "$STEAM_COMPAT_TOOL_PATHS" | cut -d: -f1)"
    protonpath="${protonpath#/run/host}"
    #some kernels report /run/host leading for it which leads to nowhere

    set | grep '^STEAM' | while read a; do
        log "$a"
    done

    launch_cmd=()
    steam_runtime=0

    log "Args: $*"

    for arg in "$@"; do
        launch_cmd+=("$arg")

        [[ "$arg" == *SteamLinuxRuntime* ]] && steam_runtime=1
        [[ "$arg" == */proton ]] && break
    done

    log "Steam launch mode: flatpak=$flatpak steam_runtime=$steam_runtime"

    if [ "$flatpak" = 1 ]; then
        log "Working around Flatpak Steam LD_AUDIT issue"
        unset LD_AUDIT
    fi

    if [[ ! "$1" == */proton ]] && [ "$steam_runtime" = 1 ]; then
        runtimepath="$(echo "$STEAM_COMPAT_TOOL_PATHS" | cut -d: -f2)"
        steamrt_checkpath
        gbm_steamrt_workaround "$runtimepath"
    fi

    log "Steam Proton launch command: ${launch_cmd[@]}"

    run_in_prefix() {
        log "run_in_prefix: $@"
        "${launch_cmd[@]}" run "$@"
    }

    wine_server=("/usr/bin/env" "WINEPREFIX=$wineprefix" "$protonpath/files/bin/wineserver")

    if [ -z "$SPOUT2PW_INSTANCE" ]; then
        if [ ! -z "$STEAM_COMPAT_INSTALL_PATH" ]; then
            export SPOUT2PW_INSTANCE="$(basename "$STEAM_COMPAT_INSTALL_PATH")"
        elif [ ! -z "$STEAM_COMPAT_APP_ID" ]; then
            export SPOUT2PW_INSTANCE="Spout2PW-$STEAM_COMPAT_APP_ID"
        fi
    fi
}

usage() {
    show_info \
"Usage:

   $0 umu-run app.exe

or set the Steam launch flags to:

   $(realpath "$0") %command%"
}

validate_paths() {
    log "Wine prefix: $wineprefix"
    if [ ! -d "$wineprefix/dosdevices" ]; then
        fatal "Could not find wine prefix at '$wineprefix'"
    fi
    cdrive="$wineprefix/dosdevices/c:/"
    system32="$cdrive/windows/system32"
    if [ ! -d "$system32" ]; then
        fatal "Could not find System32 at '$system32'"
    fi
    syswow64="$cdrive/windows/syswow64"

    log "Proton path: $protonpath"
    if [ ! -e "$protonpath/proton" ]; then
        fatal "Could not find proton at '$protonpath'"
    fi
}

spout2pw_builtindlls="spout2pw.dll"

check_spout2pw_install() {
    check_nonexist() {
        dst="$1"
        log "  Checking leftover: $dst"
        [ ! -e "$dst" ] || return 1
        return 0
    }
    check_fakedll() {
        dst="$1"
        log "  Checking fakedll: $dst"
        [ ! -e "$dst" ] && return 1
        grep -q "Wine placeholder DLL" "$dst" || return 1
        return 0
    }
    check_file() {
        src="$1"
        dst="$2"
        log "  Checking file: $dst"
        [ ! -e "$dst" ] && return 1
        cmp "$src" "$dst" &>/dev/null || return 1
        return 0
    }

    check_builtin() {
        dst="$1"
        log "  Checking builtin dll: $dst"
        [ ! -e "$dst" ] && return 1
        grep -q "Wine builtin DLL" "$dst" || return 1
        return 0
    }

    log "Checking for spout2pw files"

    # Check spout2pw.exe is present and is a real executable (not a Wine stub)
    check_file "$spout2pw/spout2pw-dlls/x86_64-windows/spout2pw.exe" "$system32/spout2pw.exe" || return 1
    [ ! -e "$syswow64/spout2pw.exe" ] || return 1

    for file in $spout2pw_builtindlls; do
        check_nonexist "$syswow64/$file" || return 1
        check_builtin "$system32/$file" || return 1
    done

    log "Checking for service"
    if ! grep -q 'Services\\\\Spout2Pw' $wineprefix/system.reg; then
        log "  Service is missing"
        return 1
    fi
    log "  Service is OK"
}

prepare_prefix() {
    if check_spout2pw_install; then
        log "Spout2PW install is up-to-date"
        return
    fi

    show_info "Installing/updating Spout2PW into Wine prefix..."

    # Delete spurious syswow64 copies
    for file in $spout2pw_builtindlls; do
        [ -e "$syswow64/$file" ] && rm -f "$syswow64/$file"
    done

    # Make sure spout2pw does not start up during the install, as it could lock the file.
    [ -e "$system32/spout2pw.exe" ] && rm -f "$system32/spout2pw.exe"
    for file in $spout2pw_builtindlls; do
        [ -e "$system32/$file" ] && rm -f "$system32/$file"
    done

    log "Trying to stop any running wineserver for this prefix"

    "${wine_server[@]}" -k 2>/dev/null || true
    "${wine_server[@]}" -w 2>/dev/null || true

    # Copy the real spout2pw.exe executable and the builtin spout2pw.dll to system32 first.
    # The INF's rundll32 setupapi call hangs if the prefix isn't fully initialized,
    # but works reliably once spout2pw.exe and spout2pw.inf are already in system32.
    cp --no-preserve=mode,ownership "$spout2pw/spout2pw-dlls/x86_64-windows/spout2pw.exe" "$system32/spout2pw.exe"
    cp --no-preserve=mode,ownership "$spout2pw/spout2pw-dlls/x86_64-windows/spout2pw.dll" "$system32/spout2pw.dll"
    cp --no-preserve=mode,ownership "$spout2pw/spout2pw.inf" "$system32/spout2pw.inf"

    # Install the service via the INF (AddService section)
    run_in_prefix cmd.exe /c "rundll32 setupapi.dll,InstallHinfSection DefaultInstall 128 C:\\windows\\system32\\spout2pw.inf" || fatal "Installation failed"

    # waiting for wineserver to exit, which guarantees system.reg is written to disk
    wine_ok=0
    timeout 30 "${wine_server[@]}" -w || wine_ok=$?

    # Wine can return from setupapi before its registry files are flushed.
    # Wait briefly for the existing on-disk verification to observe the service.
    #this only runs if for whatever reason the first waiting fails.
    if [ "$wine_ok" = 0 ]; then
        if check_spout2pw_install; then
            show_info "Installation successful"
            return
        fi
    else
        for install_check in {1..20}; do
            if check_spout2pw_install; then
                show_info "Installation successful"
                return
            fi
            sleep 0.25
        done
        fatal "Installation unsuccessful: service registration did not become visible within 5 seconds"
    fi

}

prepare_proton() {
    if ! grep -q 'WINEDLLPATH.*in os.environ' "$protonpath/proton"; then
        fatal "This Proton version is too old to work with Spout2PW.\n\nSpout2PW requires a recent Proton 10 or Proton 11 build from here: \033]8;;URL\033\\https://github.com/tasokait/proton-ge-spout2pw-fixes\033]8;;\033\\"
    fi

    declare -g version="$(grep "^;; Version:" "$protonpath/files/share/wine/wine.inf" | cut -d: -f2 | sed -e 's/^ *//' -e 's/ *$//')"
    version="${version%%}"
    log "Wine version: '$version'"

    case "$version" in
        "Wine 10."*)
        ;;
        "Wine 11."*)
        ;;
        *)
            fatal "Unsupported Wine/Proton version: $version.\n\nSpout2PW currently requires Proton 10/11."
        ;;
    esac

}

setup_env() {
    case "$version" in
        "Wine 10."*)
        export SPOUT2PW_WINE_BACKWARDS=10
    ;;
        "Wine 11."*)
        export SPOUT2PW_WINE_BACKWARDS=11
    ;;
    *)
    ;;
    esac
    export WINEDLLPATH="$spout2pw/spout2pw-dlls"
    # Silence DXVK's default info-level logging (game name, version, extensions).
    # spout2pw captures textures via the DXVK interop API and doesn't need those logs.
    if [ "$enable_debug" = 1 ]; then
        export PROTON_LOG=+spout2pw
        export PIPEWIRE_DEBUG='funnel*:5'
    fi
}

main() {
    quiet=0

    setup_logging

    log "Spout2PW install path: $spout2pw"

    enable_debug=0
    while [ "$#" -ge 1 ]; do
        case "$1" in
            -debug)
                enable_debug=1
                shift
                ;;
            -quiet)
                quiet=1
                shift
                ;;
            -*)
                fatal "Unknown argument: $1"
                ;;
            *)
                break
                ;;
        esac
    done

    check_environment
    check_pipewire
    find_gbm_backends

    verb="$1"

    case "$verb" in
        umu-run|/*/umu-run)
            setup_umu "$@"
        ;;
        wine|/*/wine|wine|/*/wine)
            setup_wine "$@"
        ;;
        */steam-launch-wrapper|*/proton)
            setup_steam "$@"
        ;;
        "")
            usage
            exit 1
        ;;
        *)
            fatal "Unknown command: $verb. spout2pw only supports Steam/Proton and umu-run."
    esac

    log "App name: ${SPOUT2PW_APPNAME:-Spout2PW}"
    log "Instance name: $SPOUT2PW_INSTANCE"

    validate_paths
    prepare_proton
    setup_env
    prepare_prefix

    ret=0
    "$@" || ret="$?"
    log "Command exit status: $ret"
    exit $ret
}

main "$@"
ret="$?"
[ "$ret" != 0 ] && fatal "Unknown error $ret, see terminal log"

