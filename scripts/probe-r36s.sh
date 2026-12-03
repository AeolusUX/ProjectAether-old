#!/bin/sh
# Read-only dArkOS inventory. Stream into sh -s with the frontend at its menu.
# Adapted from handheld-development's probe_handheld.sh.

export LC_ALL=C
# Disable persistent shader caches for optional diagnostics that honor these flags.
export MESA_SHADER_CACHE_DISABLE=true __GL_SHADER_DISK_CACHE=0

section() { printf '\n[%s]\n' "$1"; }
have() { command -v "$1" >/dev/null 2>&1; }

show() {
    [ -f "$1" ] && [ -r "$1" ] || return 0
    printf '%s:\n' "$1"
    head -n "${2:-12}" "$1" | cut -c 1-512
}

dt_text() {
    [ -f "$1" ] && [ -r "$1" ] || return 0
    printf '%s:\n' "$1"
    tr '\000' '\n' < "$1" | head -n 8 | cut -c 1-256
}

query() {
    if ! have "$1"; then
        printf '%s: unavailable\n' "$1"
    elif ! have timeout; then
        printf '%s: skipped (timeout unavailable)\n' "$1"
    else
        printf '$ %s\n' "$*"
        timeout -k 2 8 "$@" </dev/null 2>&1
        query_status=$?
        [ "$query_status" -eq 0 ] || printf '%s exit=%s\n' "$1" "$query_status"
    fi
}

section 'Firmware, CPU and ABI'
uname -a
for path in /etc/os-release /etc/arkos-version /etc/darkos-version /etc/dArkOS-version \
    /etc/arkos_version /etc/darkos_version /etc/arkos-release /etc/darkos-release \
    /etc/version /etc/debian_version /etc/device_model /etc/board; do
    show "$path" 24
done
theme=/usr/share/plymouth/themes/text.plymouth
if [ -r "$theme" ]; then
    grep -i '^[[:space:]]*title=' "$theme" | head -n 4 | cut -c 1-256
fi
for path in /boot/boot.ini /boot/uEnv.txt /boot/extlinux/extlinux.conf /extlinux/extlinux.conf; do
    [ -f "$path" ] && [ -r "$path" ] || continue
    printf '%s (display/device-tree selections):\n' "$path"
    grep -Ei '^[[:space:]]*(fdt|devicetree|fdtoverlays|.*dtb|.*(panel|rotate|fbcon))' "$path" |
        head -n 12 | cut -c 1-256
done
dt=/proc/device-tree
[ -d "$dt" ] || dt=/sys/firmware/devicetree/base
for path in model compatible chosen/fdtfile chosen/bootloader-version; do
    dt_text "$dt/$path"
done
if [ -r /proc/cmdline ]; then
    tr ' ' '\n' < /proc/cmdline |
        grep -Ei '^(panel|lcd|display|drm|video|fbcon|fdt|dtb)[[:alnum:]_.-]*=' | head -n 12 | cut -c 1-256
fi
for path in family machine revision soc_id; do show "/sys/devices/soc0/$path" 1; done
grep -E '^(processor|model name|CPU implementer|CPU architecture|CPU variant|CPU part|CPU revision|Hardware|Revision)[[:space:]]*:' \
    /proc/cpuinfo | head -n 64
show /sys/devices/system/cpu/online 1
for policy in /sys/devices/system/cpu/cpufreq/policy*; do
    [ -d "$policy" ] || continue
    for path in affected_cpus scaling_driver scaling_governor cpuinfo_min_freq cpuinfo_max_freq \
        scaling_min_freq scaling_max_freq scaling_cur_freq; do
        show "$policy/$path" 1
    done
done
if have getconf; then
    printf 'userspace LONG_BIT=%s\n' "$(getconf LONG_BIT 2>/dev/null)"
    printf 'userspace libc=%s\n' "$(getconf GNU_LIBC_VERSION 2>/dev/null)"
fi
if have dpkg; then
    printf 'dpkg arch=%s\n' "$(dpkg --print-architecture 2>/dev/null)"
    dpkg --print-foreign-architectures 2>/dev/null | head -n 8 | sed 's/^/dpkg foreign arch=/'
fi
if have dpkg-query; then
    dpkg-query -W -f='${binary:Package}\t${Version}\t${Architecture}\n' \
        'libc6*' 'libegl*' 'libgles*' 'libvulkan*' 'mesa-vulkan-drivers*' 'libsdl2*' 'libsdl3*' \
        2>/dev/null | head -n 30
fi
if have readelf; then
    readelf -h -l /bin/sh 2>/dev/null | grep -E 'Class:|Data:|Machine:|Requesting program interpreter'
elif have file; then
    file -L /bin/sh
fi

section 'Memory and frontend'
grep -E '^(MemTotal|MemFree|MemAvailable|CmaTotal|CmaFree|SwapTotal|SwapFree):' /proc/meminfo 2>/dev/null
show /proc/swaps
show /proc/sys/vm/swappiness 1
frontend_pids=$(ps -eo pid=,comm= 2>/dev/null |
    awk '$1 ~ /^[0-9]+$/ && $2 ~ /^([Ee]mulationstatio|frontend|weston|sway)/ {print $1}' | head -n 8)
if [ -z "$frontend_pids" ] && have pidof; then
    frontend_pids=$(pidof emulationstation 2>/dev/null)
fi
if [ -z "$frontend_pids" ]; then
    printf 'Frontend process not identified. Confirm the frontend was open when reporting MemAvailable.\n'
fi
for pid in $frontend_pids; do
    printf 'frontend pid=%s\n' "$pid"
    grep -E '^(Name|VmRSS):' "/proc/$pid/status" 2>/dev/null
    if [ -r "/proc/$pid/environ" ]; then
        tr '\000' '\n' < "/proc/$pid/environ" |
            grep -E '^(SDL_(VIDEODRIVER|AUDIODRIVER|VIDEO_DRIVER|AUDIO_DRIVER|AUDIO_DEVICE_NAME|AUDIO_DEVICE_SAMPLE_FRAMES|VIDEO_EGL_DRIVER|VIDEO_GL_DRIVER|GAMECONTROLLERCONFIG|GAMECONTROLLERCONFIG_FILE)|ALSA_CONFIG_PATH|AUDIODEV|CFW_NAME|DEVICE_NAME|DEVICE_ARCH)=' |
            head -n 24 | cut -c 1-2048
    else
        printf 'frontend environment not readable by this account\n'
    fi
    if [ -r "/proc/$pid/maps" ]; then
        awk '$6 ~ /\/lib(SDL|EGL|GLES|mali|vulkan|asound)/ && !seen[$6]++ {print "frontend_library=" $6}' \
            "/proc/$pid/maps" 2>/dev/null | head -n 24
    fi
done

section 'GPU, display and installed libraries'
for node in /dev/dri/card* /dev/dri/renderD* /dev/mali*; do
    [ -e "$node" ] && ls -l "$node"
done
for node in /sys/class/drm/card* /sys/class/drm/renderD* /sys/class/misc/mali*; do
    for link in "$node/device/driver" "$node/device/driver/module"; do
        if [ -L "$link" ]; then
            printf '%s -> %s\n' "$link" "$(readlink -f "$link")"
        fi
    done
done
grep -Ei 'panfrost|mali|lima|rockchip.*drm' /proc/modules 2>/dev/null | head -n 16
for node in /sys/class/drm/card*-*; do
    [ -f "$node/status" ] || continue
    for path in status enabled modes panel_orientation orientation; do show "$node/$path" 8; done
done
for node in /sys/class/graphics/fb*; do
    [ -d "$node" ] || continue
    for path in name mode virtual_size rotate bits_per_pixel; do show "$node/$path" 4; done
done
for state in /sys/kernel/debug/dri/*/state; do
    [ -r "$state" ] || continue
    printf '%s:\n' "$state"
    grep -E '(^[[:alpha:]]+\[[0-9]+\]:|^[[:space:]]+(active|mode|rotation|crtc)=|panel.orientation)' \
        "$state" | head -n 45 | cut -c 1-256
done
if [ -d "$dt" ] && have timeout && have find; then
    timeout -k 2 4 find "$dt/." -maxdepth 7 -type f \
        \( -path '*panel*/compatible' -o -path '*panel*/status' -o -path '*/display*/compatible' \
        -o -name rotation -o -name panel-orientation \) -print 2>/dev/null |
        head -n 20 | while IFS= read -r path; do
        case "$path" in
            */rotation|*/panel-orientation)
                printf '%s (raw bytes): ' "$path"
                od -An -N16 -tx1 "$path"
                ;;
            *) dt_text "$path" ;;
        esac
    done
fi
if have ldconfig; then
    ldconfig -p 2>/dev/null | grep -Ei 'lib(SDL[23]|EGL|GLES|vulkan|mali|gbm)' | head -n 45
fi
for dir in /lib /usr/lib /usr/local/lib /lib/aarch64-linux-gnu /usr/lib/aarch64-linux-gnu \
    /lib/arm-linux-gnueabihf /usr/lib/arm-linux-gnueabihf; do
    for path in "$dir"/libSDL[23]*.so* "$dir"/libEGL*.so* "$dir"/libGLES*.so* \
        "$dir"/libvulkan*.so* "$dir"/libmali*.so* "$dir"/libgbm*.so*; do
        [ -e "$path" ] && printf '%s -> %s\n' "$path" "$(readlink -f "$path")"
    done
done | head -n 60
for path in /etc/vulkan/icd.d/*.json /usr/share/vulkan/icd.d/*.json \
    /usr/local/share/vulkan/icd.d/*.json /etc/glvnd/egl_vendor.d/*.json \
    /usr/share/glvnd/egl_vendor.d/*.json; do
    [ -f "$path" ] || continue
    printf 'driver_manifest=%s\n' "$path"
    grep -E '"(library_path|api_version)"' "$path" | head -n 4 | cut -c 1-256
done
printf 'Graphics diagnostics run in the remote shell. Frontend compatibility is a separate check.\n'
query eglinfo | awk '/[Pp]latform|EGL (API|version|vendor|driver|client)|OpenGL|GL_VERSION|error|failed|exit=|unavailable|skipped|^\$/ {if (++n <= 55) print substr($0,1,256)}'
query vulkaninfo --summary | head -n 80 | cut -c 1-256

section 'PortMaster and controllers'
show_db() {
    [ -f "$1" ] && [ -r "$1" ] || return 0
    printf 'controller_db=%s -> %s\n' "$1" "$(readlink -f "$1")"
    grep -Ei 'r36s|go[- ]?super|rockchip|rk3326|rg351|odroid' "$1" | head -n 12 | cut -c 1-2048
}

awk '$2 ~ /^\/(roms2?|opt\/system\/Tools|mnt)(\/|$)/ {print "mount=" $2, "type=" $3}' /proc/mounts 2>/dev/null |
    head -n 24
seen_pm='|'
for dir in /opt/system/Tools/PortMaster /opt/tools/PortMaster /roms/tools/PortMaster \
    /roms2/tools/PortMaster /roms/ports/PortMaster /roms2/ports/PortMaster; do
    [ -d "$dir" ] || continue
    resolved=$(readlink -f "$dir" 2>/dev/null) || resolved=$dir
    case "$seen_pm" in *"|$resolved|"*) continue ;; esac
    seen_pm="$seen_pm$resolved|"
    printf 'portmaster=%s\n' "$resolved"
    for path in version VERSION version.txt; do show "$resolved/$path" 3; done
    for path in control.txt device_info.txt funcs.txt PortMaster.sh; do
        [ -f "$resolved/$path" ] && printf 'present=%s/%s\n' "$resolved" "$path"
    done
    for path in "$resolved"/config/portmaster.json "$resolved"/.harbourmaster/config.json; do
        [ -r "$path" ] || continue
        grep -E '"(version|portmaster_version)"[[:space:]]*:' "$path" | head -n 6 | cut -c 1-256
    done
    for path in "$resolved"/gamecontrollerdb.txt "$resolved"/config/gamecontrollerdb.txt \
        "$resolved"/gamecontrollerdb/*.txt; do
        show_db "$path"
    done
done
[ "$seen_pm" = '|' ] && printf 'PortMaster directory not found at the standard candidates.\n'
grep -E '^[INHB]: (Bus=|Name=|Handlers=|EV=|KEY=|ABS=)' /proc/bus/input/devices 2>/dev/null | head -n 72
printf 'Remote-shell SDL_GAMECONTROLLERCONFIG (when exported):\n'
printf '%s\n' "${SDL_GAMECONTROLLERCONFIG-}" | head -n 16 | cut -c 1-2048
printf 'Remote-shell SDL_GAMECONTROLLERCONFIG_FILE=%s\n' "${SDL_GAMECONTROLLERCONFIG_FILE-}"
for path in /usr/lib/gamecontrollerdb.txt /usr/share/gamecontrollerdb.txt /etc/gamecontrollerdb.txt \
    /usr/share/SDL_GameControllerDB/gamecontrollerdb.txt /usr/share/SDL2/gamecontrollerdb.txt \
    /usr/share/SDL3/gamecontrollerdb.txt; do
    show_db "$path"
done

section 'Audio cards, defaults and active buffers'
show /proc/asound/cards
show /proc/asound/pcm
for path in /etc/asound.conf "${HOME:-/nonexistent}/.asoundrc"; do
    [ -f "$path" ] && [ -r "$path" ] || continue
    printf '%s (default/config entries):\n' "$path"
    grep -E '^[[:space:]]*(defaults\.|pcm\.!?default|ctl\.!?default|card[[:space:]]|device[[:space:]]|type[[:space:]]|period_size|buffer_size)' \
        "$path" | head -n 20 | cut -c 1-256
done
for path in /proc/asound/card*/pcm*p/sub*/hw_params; do show "$path"; done
query aplay -L | head -n 40 | cut -c 1-256
query amixer scontents | head -n 35 | cut -c 1-256

section 'End of probe'
