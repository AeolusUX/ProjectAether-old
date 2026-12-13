#!/bin/bash
# Local graphics diagnostic. Launch from the Ports frontend.
if [ -d /opt/system/Tools/PortMaster ]; then
    controlfolder=/opt/system/Tools/PortMaster
elif [ -d /opt/tools/PortMaster ]; then
    controlfolder=/opt/tools/PortMaster
else
    controlfolder=/roms/ports/PortMaster
fi
source "$controlfolder/control.txt"
if [ -f "$controlfolder/mod_${CFW_NAME}.txt" ]; then
    source "$controlfolder/mod_${CFW_NAME}.txt"
fi
get_controls
cd "/$directory/ports/bifrost-ge-gles" || { pm_finish; exit 1; }
{
    printf 'ge_probe_started=%s\n' "$(date -Iseconds)"
    printf 'frontend_cfw=%s\n' "$CFW_NAME"
    $ESUDO chmod +x ./gles-ge-probe
    pm_platform_helper "$PWD/gles-ge-probe"
    export MESA_SHADER_CACHE_DISABLE=true
    timeout -k 2 12 ./gles-ge-probe
    printf 'ge_probe_exit=%s\n' "$?"
    printf 'ge_probe_complete=yes\n'
} >ge-gles.log 2>&1
pm_finish
