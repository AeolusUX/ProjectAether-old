#!/bin/bash
# Local frontend diagnostic. Install this file beside the gow-gpu-probe directory.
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
cd "/$directory/ports/gow-gpu-probe" || { pm_finish; exit 1; }
{
    printf 'probe_started=%s\n' "$(date -Iseconds)"
    printf 'frontend_portmaster_cfw=%s\n' "$CFW_NAME"
    $ESUDO chmod +x ./graphics-probe
    pm_platform_helper "$PWD/graphics-probe"
    export MESA_SHADER_CACHE_DISABLE=true
    timeout -k 2 8 ./graphics-probe vulkan
    printf 'vulkan_exit=%s\n' "$?"
    timeout -k 2 8 ./graphics-probe gles
    printf 'gles_exit=%s\n' "$?"
    printf 'probe_complete=yes\n'
} >probe.log 2>&1
pm_finish
